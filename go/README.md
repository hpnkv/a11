# A11 for Go

Register streaming actions, call them locally or across WebSocket, HTTP/SSE,
TCP, UDP, and WebRTC transports, coordinate concurrency with `TaskGroup`,
`Semaphore`, `Notification`, `BlockingPool`, and `Strand`, run Flow programs,
and record OpenTelemetry spans from Go using the native A11 C ABI (`a11::c_api`
v2.2).

All `import "C"` and `unsafe` calls stay inside `github.com/hpnkv/a11/go/internal/capi`.
The public `github.com/hpnkv/a11/go/a11` package exposes Go types, contexts,
channels, and errors. Ready native futures complete synchronously in one cgo call;
pending futures and action handler invocations arrive through a C event queue
drained by a dedicated Go driver goroutine, keeping Go off switched A11 fiber
stacks.

## A stream in one minute

Create an in-memory action registry, register a streaming echo handler, and stream
chunks through it locally:

```go
package main

import (
	"context"
	"fmt"

	"github.com/hpnkv/a11/go/a11"
)

func main() {
	ctx := context.Background()

	reg, _ := a11.NewActionRegistry()
	defer reg.Close()

	schema := a11.NewActionSchema("echo", "Echo stream").
		AddInput("in", "text", true, false).
		AddOutput("out", "text", true, false)

	_ = reg.Register(schema, func(ctx context.Context, act *a11.Action) error {
		in, err := act.Input("in")
		if err != nil {
			return err
		}
		defer in.Close()
		out, err := act.Output("out")
		if err != nil {
			return err
		}
		defer out.Close()

		for {
			chunk, ok, err := in.Next(ctx)
			if err != nil {
				return err
			}
			if !ok {
				return out.Finalize(ctx)
			}
			err = out.PutMove(ctx, chunk)
			chunk.Close()
			if err != nil {
				return err
			}
		}
	})

	nm, _ := a11.NewNodeMap()
	defer nm.Close()

	act, _ := reg.MakeAction("echo", "", a11.WithNodeMap(nm))
	defer act.Close()
	_ = act.Run(ctx)

	in, _ := act.Input("in")
	defer in.Close()
	out, _ := act.Output("out")
	defer out.Close()

	_ = in.PutBytes(ctx, []byte("hello from Go"), a11.MediaTypeText)
	_ = in.Finalize(ctx)

	reply, ok, _ := out.Next(ctx)
	if ok {
		fmt.Println(string(reply.Data()))
		reply.Close()
	}
	_ = act.Wait(ctx)
	_ = act.WaitForCleanup(ctx)
}
```

## Build and link against native A11

Point cgo at the A11 C API headers and static library using `CGO_CPPFLAGS` and
`CGO_LDFLAGS`, or generate a `pkg-config` file from [a11.pc.in](a11.pc.in).

### Build with CGO_CPPFLAGS and CGO_LDFLAGS

```bash
export CGO_CPPFLAGS="-I/path/to/pyae/cpp"
export CGO_LDFLAGS="/path/to/libA11C.a"
cd go && go test -v ./...
```

Platform system libraries and frameworks (macOS `Foundation`, `CoreServices`,
`Security`, `CoreFoundation`, `SystemConfiguration`, `CoreAudio`, `AudioToolbox`,
`AVFoundation`, `Accelerate`, `Metal`, `MetalKit`, `WebKit`, `GSS`, `-lc++`, `-lz`;
Linux `-lstdc++ -lm -lpthread -ldl -lz`) are configured in `internal/capi`.

### Build with pkg-config and A11_SDK_PREFIX

Install the headers (`a11/c_api/*.h`) under `${A11_SDK_PREFIX}/include` and
`libA11C.a` under `${A11_SDK_PREFIX}/lib`, render `a11.pc.in`, and build with the
`a11_pkgconfig` build tag:

```bash
sed "s|@A11_SDK_PREFIX@|${A11_SDK_PREFIX}|g" a11.pc.in > "${A11_SDK_PREFIX}/lib/pkgconfig/a11.pc"
PKG_CONFIG_PATH="${A11_SDK_PREFIX}/lib/pkgconfig" go test -tags a11_pkgconfig ./...
```

## Verify safety and leaks

Run the test suite with the Go race detector and strict cgo pointer checking:

```bash
go vet ./...
go test -v -race ./...
GOEXPERIMENT=cgocheck2 go test ./...
```
