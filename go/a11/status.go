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

// Package a11 provides Go bindings for the A11 concurrent action and streaming runtime.
package a11

import (
	"context"
	"errors"
	"fmt"

	"github.com/hpnkv/a11/go/internal/capi"
)

// Feature identifies optional native capabilities compiled into the linked A11 library.
type Feature uint64

const (
	FeatureFoundations   Feature = 1 << 0
	FeatureSearch        Feature = 1 << 1
	FeatureSearchGit     Feature = 1 << 2
	FeatureRuntime       Feature = 1 << 3
	FeatureSQLite        Feature = 1 << 4
	FeatureRedis         Feature = 1 << 5
	FeatureHTTP          Feature = 1 << 6
	FeatureWebRTC        Feature = 1 << 7
	FeatureAudio         Feature = 1 << 8
	FeatureFlowActions   Feature = 1 << 9
	FeatureOtlpHTTP      Feature = 1 << 10
	FeatureProcessLocal  Feature = 1 << 11
	FeatureIoShm         Feature = 1 << 12
	FeatureShmWireStream Feature = 1 << 13
	FeatureZstd          Feature = 1 << 14
	FeatureSearchActions Feature = 1 << 15
)

// AbiInfo describes the linked native C ABI version and build capabilities.
type AbiInfo struct {
	Major       uint32
	Minor       uint32
	PointerSize uint32
	Features    Feature
	PageSize    uint64
	Version     string
	TargetOS    string
	TargetArch  string
}

// HasFeature reports whether all bits in f are enabled in the linked library.
func (a AbiInfo) HasFeature(f Feature) bool {
	return (a.Features & f) == f
}

// QueryAbiInfo queries ABI version, page size, capabilities, and target metadata.
func QueryAbiInfo() (AbiInfo, error) {
	raw, st := capi.QueryAbiInfo()
	if err := statusToErr(st); err != nil {
		return AbiInfo{}, err
	}
	return AbiInfo{
		Major:       raw.Major,
		Minor:       raw.Minor,
		PointerSize: raw.PointerSize,
		Features:    Feature(raw.Features),
		PageSize:    raw.PageSize,
		Version:     raw.Version,
		TargetOS:    raw.TargetOS,
		TargetArch:  raw.TargetArch,
	}, nil
}

// HandleStats reports live native C ABI handle counts for leak verification.
type HandleStats struct {
	LiveStatuses       uint64
	LiveBuffers        uint64
	LiveFutures        uint64
	LivePromises       uint64
	LiveRuntimeHandles uint64
}

// Total returns the sum of all live native handle categories.
func (h HandleStats) Total() uint64 {
	return h.LiveStatuses + h.LiveBuffers + h.LiveFutures + h.LivePromises + h.LiveRuntimeHandles
}

// HandleCounters returns current live C ABI handle counts.
func HandleCounters() (HandleStats, error) {
	raw, st := capi.GetHandleCounters()
	if err := statusToErr(st); err != nil {
		return HandleStats{}, err
	}
	return HandleStats{
		LiveStatuses:       raw.LiveStatuses,
		LiveBuffers:        raw.LiveBuffers,
		LiveFutures:        raw.LiveFutures,
		LivePromises:       raw.LivePromises,
		LiveRuntimeHandles: raw.LiveRuntimeHandles,
	}, nil
}

// FiberReport captures a live introspection report of parked native fibers.
func FiberReport() (string, error) {
	rep, st := capi.FiberReport()
	if err := statusToErr(st); err != nil {
		return "", err
	}
	return rep, nil
}

// SetFiberWatchdog enables or disables the native fiber stall watchdog (0 disables).
func SetFiberWatchdog(seconds uint32) {
	capi.SetFiberWatchdog(seconds)
}

// OnFiber reports whether the calling OS thread is executing on an A11 fiber.
func OnFiber() bool {
	return capi.OnFiber()
}

// StatusCode represents canonical Abseil status codes used across A11.
type StatusCode int32

const (
	CodeOK                 StatusCode = 0
	CodeCancelled          StatusCode = 1
	CodeUnknown            StatusCode = 2
	CodeInvalidArgument    StatusCode = 3
	CodeDeadlineExceeded   StatusCode = 4
	CodeNotFound           StatusCode = 5
	CodeAlreadyExists      StatusCode = 6
	CodePermissionDenied   StatusCode = 7
	CodeResourceExhausted  StatusCode = 8
	CodeFailedPrecondition StatusCode = 9
	CodeAborted            StatusCode = 10
	CodeOutOfRange         StatusCode = 11
	CodeUnimplemented      StatusCode = 12
	CodeInternal           StatusCode = 13
	CodeUnavailable        StatusCode = 14
	CodeDataLoss           StatusCode = 15
	CodeUnauthenticated    StatusCode = 16
)

var statusCodeNames = [...]string{
	CodeOK:                 "OK",
	CodeCancelled:          "CANCELLED",
	CodeUnknown:            "UNKNOWN",
	CodeInvalidArgument:    "INVALID_ARGUMENT",
	CodeDeadlineExceeded:   "DEADLINE_EXCEEDED",
	CodeNotFound:           "NOT_FOUND",
	CodeAlreadyExists:      "ALREADY_EXISTS",
	CodePermissionDenied:   "PERMISSION_DENIED",
	CodeResourceExhausted:  "RESOURCE_EXHAUSTED",
	CodeFailedPrecondition: "FAILED_PRECONDITION",
	CodeAborted:            "ABORTED",
	CodeOutOfRange:         "OUT_OF_RANGE",
	CodeUnimplemented:      "UNIMPLEMENTED",
	CodeInternal:           "INTERNAL",
	CodeUnavailable:        "UNAVAILABLE",
	CodeDataLoss:           "DATA_LOSS",
	CodeUnauthenticated:    "UNAUTHENTICATED",
}

func (c StatusCode) String() string {
	if c >= 0 && int(c) < len(statusCodeNames) {
		return statusCodeNames[c]
	}
	return fmt.Sprintf("STATUS_CODE(%d)", int32(c))
}

// StatusDetailsPayloadURL identifies A11's JSON structured-details payload on a Status.
const StatusDetailsPayloadURL = "type.a11.dev/status-details+json"

// StatusPayload carries one typed attachment on a Status or Error.
type StatusPayload struct {
	TypeURL string
	Data    []byte
}

// Status carries a canonical status code, message, and optional attachments as a value.
type Status struct {
	Code     StatusCode
	Message  string
	Payloads []StatusPayload
}

// NewStatus constructs a Status value.
func NewStatus(code StatusCode, message string, payloads ...StatusPayload) Status {
	if code == CodeOK {
		return Status{Code: CodeOK}
	}
	return Status{
		Code:     code,
		Message:  message,
		Payloads: clonePayloads(payloads),
	}
}

// IsOK reports whether the status represents success.
func (s Status) IsOK() bool {
	return s.Code == CodeOK
}

// Err returns nil when s is OK, or an *Error carrying s otherwise.
func (s Status) Err() error {
	if s.IsOK() {
		return nil
	}
	return &Error{
		Code:     s.Code,
		Message:  s.Message,
		Payloads: clonePayloads(s.Payloads),
	}
}

func (s Status) String() string {
	if s.Message == "" {
		return s.Code.String()
	}
	return s.Code.String() + ": " + s.Message
}

// Error is the structured A11 error type returned by failed operations.
type Error struct {
	Code     StatusCode
	Message  string
	Payloads []StatusPayload
}

// Sentinel errors for matching with errors.Is.
var (
	ErrCancelled          = &Error{Code: CodeCancelled}
	ErrUnknown            = &Error{Code: CodeUnknown}
	ErrInvalidArgument    = &Error{Code: CodeInvalidArgument}
	ErrDeadlineExceeded   = &Error{Code: CodeDeadlineExceeded}
	ErrNotFound           = &Error{Code: CodeNotFound}
	ErrAlreadyExists      = &Error{Code: CodeAlreadyExists}
	ErrPermissionDenied   = &Error{Code: CodePermissionDenied}
	ErrResourceExhausted  = &Error{Code: CodeResourceExhausted}
	ErrFailedPrecondition = &Error{Code: CodeFailedPrecondition}
	ErrAborted            = &Error{Code: CodeAborted}
	ErrOutOfRange         = &Error{Code: CodeOutOfRange}
	ErrUnimplemented      = &Error{Code: CodeUnimplemented}
	ErrInternal           = &Error{Code: CodeInternal}
	ErrUnavailable        = &Error{Code: CodeUnavailable}
	ErrDataLoss           = &Error{Code: CodeDataLoss}
	ErrUnauthenticated    = &Error{Code: CodeUnauthenticated}
)

// NewError constructs an *Error with the given code, message, and optional payloads.
func NewError(code StatusCode, message string, payloads ...StatusPayload) *Error {
	return &Error{
		Code:     code,
		Message:  message,
		Payloads: clonePayloads(payloads),
	}
}

func (e *Error) Error() string {
	if e == nil {
		return "<nil>"
	}
	if e.Message == "" {
		return e.Code.String()
	}
	return e.Code.String() + ": " + e.Message
}

// Status returns the Error's code, message, and payloads as a Status value.
func (e *Error) Status() Status {
	if e == nil {
		return Status{Code: CodeOK}
	}
	return Status{
		Code:     e.Code,
		Message:  e.Message,
		Payloads: clonePayloads(e.Payloads),
	}
}

// Is matches another *Error with the same Code, or context.Canceled / context.DeadlineExceeded.
func (e *Error) Is(target error) bool {
	if e == nil {
		return false
	}
	if te, ok := target.(*Error); ok && te != nil {
		return e.Code == te.Code
	}
	if target == context.Canceled && e.Code == CodeCancelled {
		return true
	}
	if target == context.DeadlineExceeded && e.Code == CodeDeadlineExceeded {
		return true
	}
	return false
}

// StatusFromError converts any Go error to an A11 Status.
func StatusFromError(err error) Status {
	if err == nil {
		return Status{Code: CodeOK}
	}
	var a11Err *Error
	if errors.As(err, &a11Err) {
		return a11Err.Status()
	}
	if errors.Is(err, context.DeadlineExceeded) {
		return Status{Code: CodeDeadlineExceeded, Message: err.Error()}
	}
	if errors.Is(err, context.Canceled) {
		return Status{Code: CodeCancelled, Message: err.Error()}
	}
	return Status{Code: CodeUnknown, Message: err.Error()}
}

func clonePayloads(src []StatusPayload) []StatusPayload {
	if len(src) == 0 {
		return nil
	}
	out := make([]StatusPayload, len(src))
	for i, p := range src {
		var d []byte
		if len(p.Data) > 0 {
			d = make([]byte, len(p.Data))
			copy(d, p.Data)
		}
		out[i] = StatusPayload{TypeURL: p.TypeURL, Data: d}
	}
	return out
}

func statusFromCAPI(s capi.StatusData) Status {
	out := Status{
		Code:    StatusCode(s.Code),
		Message: s.Message,
	}
	if len(s.Payloads) > 0 {
		out.Payloads = make([]StatusPayload, len(s.Payloads))
		for i, p := range s.Payloads {
			out.Payloads[i] = StatusPayload{TypeURL: p.TypeURL, Data: p.Data}
		}
	}
	return out
}

func statusToCAPI(s Status) capi.StatusData {
	out := capi.StatusData{
		Code:    int32(s.Code),
		Message: s.Message,
	}
	if len(s.Payloads) > 0 {
		out.Payloads = make([]capi.StatusPayload, len(s.Payloads))
		for i, p := range s.Payloads {
			out.Payloads[i] = capi.StatusPayload{TypeURL: p.TypeURL, Data: p.Data}
		}
	}
	return out
}

func statusToErr(s capi.StatusData) error {
	if s.IsOK() {
		return nil
	}
	return statusFromCAPI(s).Err()
}

// RoundTripStatus sends a Status through the native C ABI status representation and back.
func RoundTripStatus(s Status) Status {
	return statusFromCAPI(capi.RoundTripStatus(statusToCAPI(s)))
}
