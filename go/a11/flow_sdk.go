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

package a11

import (
	"context"
	"time"

	"github.com/hpnkv/a11/go/internal/capi"
)

// FlowServiceHandle dispatches one Flow tooling JSON request (check, format, inspect,
// highlight, complete) and returns the JSON response envelope.
func FlowServiceHandle(requestJSON string) (string, error) {
	resp, st := capi.FlowServiceHandle(requestJSON)
	if err := statusToErr(st); err != nil {
		return "", err
	}
	return resp, nil
}

// FlowRunOptions configures execution of a Flow program via FlowRun.
type FlowRunOptions struct {
	SourceName     string
	Registry       *ActionRegistry
	RootDir        string
	Writable       bool
	DispatchStream *WireStream
	Session        *Session
	Timeout        time.Duration
}

// FlowRun executes source with A11's native Flow interpreter and returns the exit code.
func FlowRun(ctx context.Context, source string, opts *FlowRunOptions) (int64, error) {
	var cfg FlowRunOptions
	if opts != nil {
		cfg = *opts
	}
	var reg *capi.ActionRegistry
	if cfg.Registry != nil {
		reg = cfg.Registry.raw
	}
	var ws *capi.WireStream
	if cfg.DispatchStream != nil {
		ws = cfg.DispatchStream.raw
	}
	var sess *capi.Session
	if cfg.Session != nil {
		sess = cfg.Session.raw
	}
	timeoutNanos := cfg.Timeout.Nanoseconds()
	if timeoutNanos <= 0 && ctx != nil {
		if dl, ok := ctx.Deadline(); ok {
			if rem := time.Until(dl); rem > 0 {
				timeoutNanos = rem.Nanoseconds()
			}
		}
	}
	fut, st := capi.FlowInterpreterRun(source, cfg.SourceName, reg, cfg.RootDir, cfg.Writable, ws, sess, timeoutNanos)
	if err := statusToErr(st); err != nil {
		return 0, err
	}
	defer fut.Close()
	exitCode, waitSt := fut.Await(ctx)
	if err := statusToErr(waitSt); err != nil {
		return 0, err
	}
	return exitCode, nil
}

// ObsExporter selects the OpenTelemetry span exporter backend.
type ObsExporter int32

const (
	ObsExporterInMemory ObsExporter = 1
	ObsExporterOstream  ObsExporter = 2
	ObsExporterOtlpHTTP ObsExporter = 3
)

// ObsConfigure initializes A11's native observability provider.
func ObsConfigure(serviceName string, exporter ObsExporter, otlpEndpoint string, otlpHeaders map[string]string, simpleProcessor bool) error {
	return statusToErr(capi.ObsConfigure(serviceName, int32(exporter), otlpEndpoint, otlpHeaders, simpleProcessor))
}

// ObsIsConfigured reports whether observability is currently configured.
func ObsIsConfigured() bool {
	return capi.ObsIsConfigured()
}

// ObsRecordedSpanCount returns the count of spans recorded by the in-memory exporter.
func ObsRecordedSpanCount() int {
	return capi.ObsRecordedSpanCount()
}

// ObsClearRecordedSpans discards recorded in-memory spans.
func ObsClearRecordedSpans() {
	capi.ObsClearRecordedSpans()
}

// ObsShutdown flushes and shuts down the native observability provider.
func ObsShutdown() {
	capi.ObsShutdown()
}

// ObsSpanKind selects the OpenTelemetry span kind.
type ObsSpanKind int32

const (
	ObsSpanInternal ObsSpanKind = 0
	ObsSpanServer   ObsSpanKind = 1
	ObsSpanClient   ObsSpanKind = 2
	ObsSpanProducer ObsSpanKind = 3
	ObsSpanConsumer ObsSpanKind = 4
)

// ObsSpan wraps a native OpenTelemetry span started on A11's observability provider.
type ObsSpan struct {
	raw *capi.ObsSpan
}

// StartRootSpan starts a root tracing span with an optional preassigned hex traceID.
func StartRootSpan(name string, kind ObsSpanKind, traceID string) (*ObsSpan, error) {
	raw, st := capi.StartRootSpan(name, int32(kind), traceID)
	if err := statusToErr(st); err != nil {
		return nil, err
	}
	return &ObsSpan{raw: raw}, nil
}

// StartChildSpan starts a child tracing span under parent.
func StartChildSpan(name string, kind ObsSpanKind, parent *ObsSpan) (*ObsSpan, error) {
	if parent == nil || parent.raw == nil {
		return nil, NewError(CodeInvalidArgument, "parent span is nil")
	}
	raw, st := capi.StartChildSpan(name, int32(kind), parent.raw)
	if err := statusToErr(st); err != nil {
		return nil, err
	}
	return &ObsSpan{raw: raw}, nil
}

// IsRecording reports whether the span is actively recording telemetry.
func (s *ObsSpan) IsRecording() bool {
	if s == nil || s.raw == nil {
		return false
	}
	return s.raw.IsRecording()
}

// TraceID returns the span's hexadecimal trace identifier.
func (s *ObsSpan) TraceID() (string, error) {
	if s == nil || s.raw == nil {
		return "", NewError(CodeFailedPrecondition, "obs span is closed")
	}
	id, st := s.raw.TraceID()
	if err := statusToErr(st); err != nil {
		return "", err
	}
	return id, nil
}

// SpanID returns the span's hexadecimal span identifier.
func (s *ObsSpan) SpanID() (string, error) {
	if s == nil || s.raw == nil {
		return "", NewError(CodeFailedPrecondition, "obs span is closed")
	}
	id, st := s.raw.SpanID()
	if err := statusToErr(st); err != nil {
		return "", err
	}
	return id, nil
}

// SetStringAttribute attaches a string attribute to the span.
func (s *ObsSpan) SetStringAttribute(key, value string) {
	if s != nil && s.raw != nil {
		s.raw.SetStringAttribute(key, value)
	}
}

// SetIntAttribute attaches an integer attribute to the span.
func (s *ObsSpan) SetIntAttribute(key string, value int64) {
	if s != nil && s.raw != nil {
		s.raw.SetIntAttribute(key, value)
	}
}

// AddEvent records a named event on the span.
func (s *ObsSpan) AddEvent(name string) {
	if s != nil && s.raw != nil {
		s.raw.AddEvent(name)
	}
}

// SetStatus sets the span's status from an A11 Status value.
func (s *ObsSpan) SetStatus(status Status) {
	if s != nil && s.raw != nil {
		s.raw.SetStatus(statusToCAPI(status))
	}
}

// End ends the span explicitly.
func (s *ObsSpan) End() {
	if s != nil && s.raw != nil {
		s.raw.End()
	}
}

// Close releases the native span handle (ending it if still active). Close is idempotent.
func (s *ObsSpan) Close() error {
	if s != nil && s.raw != nil {
		s.raw.Close()
	}
	return nil
}

// AudioDeviceInfo describes one native audio input device.
type AudioDeviceInfo struct {
	Index             int
	MaxInputChannels  int
	DefaultSampleRate float64
	IsDefaultInput    bool
	Name              string
	HostAPI           string
}

// AudioListInputDevices enumerates available audio input devices.
func AudioListInputDevices() ([]AudioDeviceInfo, error) {
	raws, st := capi.AudioListInputDevices()
	if err := statusToErr(st); err != nil {
		return nil, err
	}
	out := make([]AudioDeviceInfo, len(raws))
	for i, d := range raws {
		out[i] = AudioDeviceInfo{
			Index:             d.Index,
			MaxInputChannels:  d.MaxInputChannels,
			DefaultSampleRate: d.DefaultSampleRate,
			IsDefaultInput:    d.IsDefaultInput,
			Name:              d.Name,
			HostAPI:           d.HostAPI,
		}
	}
	return out, nil
}
