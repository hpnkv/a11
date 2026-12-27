// Copyright 2026 The A11 Authors
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

package main

import (
	"context"
	"encoding/json"
	"fmt"
	"os"
	"strconv"
	"time"

	"github.com/hpnkv/a11/go/a11"
)

func run(ctx context.Context, port uint16) error {
	registry, err := a11.NewActionRegistry()
	if err != nil {
		return fmt.Errorf("create registry: %w", err)
	}
	defer registry.Close()

	schema := a11.NewActionSchema("echo", "Echoes text chunks back to the caller").
		AddInput("message", "str", true, false).
		AddOutput("reply", "str", true, false)

	err = registry.Register(schema, func(ctx context.Context, action *a11.Action) error {
		input, err := action.Input("message")
		if err != nil {
			return err
		}
		defer input.Close()

		output, err := action.Output("reply")
		if err != nil {
			return err
		}
		defer output.Close()

		for {
			chunk, ok, err := input.Next(ctx)
			if err != nil {
				return err
			}
			if !ok {
				return output.Finalize(ctx)
			}
			reply := []byte("Echo: " + string(chunk.Data()))
			chunk.Close()
			if err := output.PutBytes(ctx, reply, a11.MediaTypeText); err != nil {
				return err
			}
		}
	})
	if err != nil {
		return fmt.Errorf("register echo: %w", err)
	}

	if err := runWebSocketEcho(ctx, registry, port); err != nil {
		return err
	}

	flowSource := "flow {\n  first = run echo(message: \"hello from Flow\")\n  string reply = take first.reply\n  run echo(message: reply)\n}\n"
	reqJSON, err := json.Marshal(map[string]string{
		"method": "check",
		"source": flowSource,
	})
	if err != nil {
		return fmt.Errorf("marshal flow check request: %w", err)
	}
	checkResp, err := a11.FlowServiceHandle(string(reqJSON))
	if err != nil {
		return fmt.Errorf("flow check: %w", err)
	}
	fmt.Printf("Flow check: %s\n", checkResp)

	exitCode, err := a11.FlowRun(ctx, flowSource, &a11.FlowRunOptions{
		SourceName: "echo.flow",
		Registry:   registry,
	})
	if err != nil {
		return fmt.Errorf("flow run: %w", err)
	}
	fmt.Printf("Flow exit code: %d\n", exitCode)
	return nil
}

func runWebSocketEcho(ctx context.Context, registry *a11.ActionRegistry, port uint16) error {
	service, err := a11.NewService(registry, nil, true)
	if err != nil {
		return fmt.Errorf("create service: %w", err)
	}
	defer service.Close()

	server, err := a11.NewWebSocketServer(service, "127.0.0.1", port, "", "")
	if err != nil {
		return fmt.Errorf("start websocket server: %w", err)
	}
	defer server.Close()

	url := fmt.Sprintf("ws://127.0.0.1:%d/a11", server.Port())
	stream, err := a11.DialWebSocket(url, a11.WithVerifyPeer(false))
	if err != nil {
		return fmt.Errorf("dial websocket: %w", err)
	}
	defer stream.Close()

	nodeMap, err := a11.NewNodeMap()
	if err != nil {
		return fmt.Errorf("create node map: %w", err)
	}
	defer nodeMap.Close()

	session, err := a11.NewSession(nodeMap, nil, nil)
	if err != nil {
		return fmt.Errorf("create session: %w", err)
	}
	defer session.Close()

	if err := session.AddStream(ctx, stream, false); err != nil {
		return fmt.Errorf("add stream: %w", err)
	}

	action, err := registry.MakeAction(
		"echo",
		"",
		a11.WithNodeMap(nodeMap),
		a11.WithWireStream(stream),
		a11.WithSession(session),
	)
	if err != nil {
		return fmt.Errorf("make action: %w", err)
	}
	defer action.Close()

	input, err := action.Input("message")
	if err != nil {
		return fmt.Errorf("get input: %w", err)
	}
	defer input.Close()

	output, err := action.Output("reply")
	if err != nil {
		return fmt.Errorf("get output: %w", err)
	}
	defer output.Close()

	for _, msg := range []string{"hello from Go", "streaming chunk"} {
		if err := input.PutBytes(ctx, []byte(msg), a11.MediaTypeText); err != nil {
			return fmt.Errorf("put chunk: %w", err)
		}
	}
	if err := input.Finalize(ctx, a11.WithFinalizeWait(false), a11.WithFinalizeCloseWriter(true)); err != nil {
		return fmt.Errorf("finalize input: %w", err)
	}

	if err := action.Call(ctx); err != nil {
		return fmt.Errorf("call echo: %w", err)
	}
	dispatch, err := action.WaitForDispatch(ctx)
	if err != nil {
		return fmt.Errorf("wait for dispatch: %w", err)
	}
	if !dispatch.IsOK() {
		return fmt.Errorf("dispatch rejected: %w", dispatch.Err())
	}

	for chunk, err := range output.Chunks(ctx) {
		if err != nil {
			return fmt.Errorf("read reply: %w", err)
		}
		fmt.Println(string(chunk.Data()))
		chunk.Close()
	}

	if err := action.Wait(ctx); err != nil {
		return fmt.Errorf("wait for action: %w", err)
	}
	if err := action.WaitForCleanup(ctx); err != nil {
		return fmt.Errorf("wait for cleanup: %w", err)
	}
	if err := session.HalfClose(); err != nil {
		return fmt.Errorf("half-close session: %w", err)
	}
	if err := session.Done(ctx); err != nil {
		return fmt.Errorf("wait for session done: %w", err)
	}
	if err := server.Stop(); err != nil {
		return fmt.Errorf("stop websocket server: %w", err)
	}
	return nil
}

func main() {
	var port uint16
	if len(os.Args) > 1 {
		parsed, err := strconv.ParseUint(os.Args[1], 10, 16)
		if err != nil {
			fmt.Fprintf(os.Stderr, "invalid port %q: %v\n", os.Args[1], err)
			os.Exit(2)
		}
		port = uint16(parsed)
	}

	ctx, cancel := context.WithTimeout(context.Background(), 15*time.Second)
	defer cancel()

	if err := run(ctx, port); err != nil {
		fmt.Fprintf(os.Stderr, "error: %v\n", err)
		os.Exit(1)
	}
}
