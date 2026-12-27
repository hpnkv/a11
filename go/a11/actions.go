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

	"github.com/hpnkv/a11/go/internal/capi"
)

// PortSchema describes a single named input or output port on an ActionSchema.
type PortSchema struct {
	Name     string
	Type     string
	Required bool
	Unary    bool
}

// ActionSchema describes an action's name, documentation, and port signatures.
type ActionSchema struct {
	Name        string
	Description string
	Inputs      []PortSchema
	Outputs     []PortSchema
}

// NewActionSchema constructs an ActionSchema value.
func NewActionSchema(name, description string) *ActionSchema {
	return &ActionSchema{
		Name:        name,
		Description: description,
	}
}

// AddInput appends an input port specification and returns s for chaining.
func (s *ActionSchema) AddInput(name, portType string, required, unary bool) *ActionSchema {
	s.Inputs = append(s.Inputs, PortSchema{
		Name:     name,
		Type:     portType,
		Required: required,
		Unary:    unary,
	})
	return s
}

// AddOutput appends an output port specification and returns s for chaining.
func (s *ActionSchema) AddOutput(name, portType string, required, unary bool) *ActionSchema {
	s.Outputs = append(s.Outputs, PortSchema{
		Name:     name,
		Type:     portType,
		Required: required,
		Unary:    unary,
	})
	return s
}

// ActionHandler implements a Go-backed A11 action.
// Panics and runtime.Goexit inside the handler are recovered and reported as INTERNAL.
type ActionHandler func(ctx context.Context, action *Action) error

type makeActionConfig struct {
	nodeMap *NodeMap
	stream  *WireStream
	session *Session
}

// MakeActionOption configures ActionRegistry.MakeAction.
type MakeActionOption func(*makeActionConfig)

// WithNodeMap binds the action's ports to nodeMap.
func WithNodeMap(nodeMap *NodeMap) MakeActionOption {
	return func(c *makeActionConfig) { c.nodeMap = nodeMap }
}

// WithWireStream associates stream with a remote action call.
func WithWireStream(stream *WireStream) MakeActionOption {
	return func(c *makeActionConfig) { c.stream = stream }
}

// WithSession associates session with a remote action call.
func WithSession(session *Session) MakeActionOption {
	return func(c *makeActionConfig) { c.session = session }
}

// ActionRegistry stores action schemas and handlers for local runs and remote serving.
type ActionRegistry struct {
	raw *capi.ActionRegistry
}

// NewActionRegistry creates an empty ActionRegistry.
func NewActionRegistry() (*ActionRegistry, error) {
	raw, st := capi.NewActionRegistry()
	if err := statusToErr(st); err != nil {
		return nil, err
	}
	return &ActionRegistry{raw: raw}, nil
}

// Register binds schema to handler in the registry.
func (r *ActionRegistry) Register(schema *ActionSchema, handler ActionHandler) error {
	if r == nil || r.raw == nil {
		return NewError(CodeFailedPrecondition, "action registry is closed")
	}
	if schema == nil {
		return NewError(CodeInvalidArgument, "schema is nil")
	}
	if handler == nil {
		return NewError(CodeInvalidArgument, "handler is nil")
	}
	spec := capi.ActionSchemaSpec{
		Name:        schema.Name,
		Description: schema.Description,
		Inputs:      make([]capi.PortSpec, len(schema.Inputs)),
		Outputs:     make([]capi.PortSpec, len(schema.Outputs)),
	}
	for i, p := range schema.Inputs {
		spec.Inputs[i] = capi.PortSpec{
			Name:     p.Name,
			Type:     p.Type,
			Required: p.Required,
			Unary:    p.Unary,
		}
	}
	for i, p := range schema.Outputs {
		spec.Outputs[i] = capi.PortSpec{
			Name:     p.Name,
			Type:     p.Type,
			Required: p.Required,
			Unary:    p.Unary,
		}
	}
	return statusToErr(r.raw.Register(spec, func(rawAct *capi.Action) capi.StatusData {
		ctx, cancel := context.WithCancelCause(context.Background())
		defer cancel(nil)
		err := handler(ctx, &Action{raw: rawAct})
		return statusToCAPI(StatusFromError(err))
	}))
}

// RegisterFlowActions registers the native Flow standard action library.
func (r *ActionRegistry) RegisterFlowActions(rootDir string, writable bool) error {
	if r == nil || r.raw == nil {
		return NewError(CodeFailedPrecondition, "action registry is closed")
	}
	return statusToErr(r.raw.RegisterFlowActions(rootDir, writable))
}

// RegisterAudioActions registers the native Audio SDK actions.
func (r *ActionRegistry) RegisterAudioActions() error {
	if r == nil || r.raw == nil {
		return NewError(CodeFailedPrecondition, "action registry is closed")
	}
	return statusToErr(r.raw.RegisterAudioActions())
}

// RegisterSearchActions registers the native Search SDK actions scoped to rootDir.
func (r *ActionRegistry) RegisterSearchActions(rootDir string) error {
	if r == nil || r.raw == nil {
		return NewError(CodeFailedPrecondition, "action registry is closed")
	}
	return statusToErr(r.raw.RegisterSearchActions(rootDir))
}

// RegisterHttpActions registers the native HTTP SDK actions.
func (r *ActionRegistry) RegisterHttpActions() error {
	if r == nil || r.raw == nil {
		return NewError(CodeFailedPrecondition, "action registry is closed")
	}
	return statusToErr(r.raw.RegisterHttpActions())
}

// Unregister removes actionName from the registry.
func (r *ActionRegistry) Unregister(actionName string) error {
	if r == nil || r.raw == nil {
		return NewError(CodeFailedPrecondition, "action registry is closed")
	}
	return statusToErr(r.raw.Unregister(actionName))
}

// IsRegistered reports whether actionName is registered.
func (r *ActionRegistry) IsRegistered(actionName string) bool {
	if r == nil || r.raw == nil {
		return false
	}
	return r.raw.IsRegistered(actionName)
}

// MakeAction instantiates an Action handle for local execution or remote dispatch.
func (r *ActionRegistry) MakeAction(name, actionID string, opts ...MakeActionOption) (*Action, error) {
	if r == nil || r.raw == nil {
		return nil, NewError(CodeFailedPrecondition, "action registry is closed")
	}
	var cfg makeActionConfig
	for _, opt := range opts {
		if opt != nil {
			opt(&cfg)
		}
	}
	var nm *capi.NodeMap
	if cfg.nodeMap != nil {
		nm = cfg.nodeMap.raw
	}
	var ws *capi.WireStream
	if cfg.stream != nil {
		ws = cfg.stream.raw
	}
	var sess *capi.Session
	if cfg.session != nil {
		sess = cfg.session.raw
	}
	raw, st := r.raw.MakeAction(name, actionID, nm, ws, sess)
	if err := statusToErr(st); err != nil {
		return nil, err
	}
	return &Action{raw: raw}, nil
}

// Close releases the registry handle and waits for active Go handlers to complete.
func (r *ActionRegistry) Close() error {
	if r != nil && r.raw != nil {
		r.raw.Close()
	}
	return nil
}

// Action represents one local or remote action invocation.
type Action struct {
	raw *capi.Action
}

// ID returns the action instance identifier.
func (a *Action) ID() (string, error) {
	if a == nil || a.raw == nil {
		return "", NewError(CodeFailedPrecondition, "action is closed")
	}
	id, st := a.raw.ID()
	if err := statusToErr(st); err != nil {
		return "", err
	}
	return id, nil
}

// Name returns the registered schema name of the action.
func (a *Action) Name() (string, error) {
	if a == nil || a.raw == nil {
		return "", NewError(CodeFailedPrecondition, "action is closed")
	}
	name, st := a.raw.Name()
	if err := statusToErr(st); err != nil {
		return "", err
	}
	return name, nil
}

// Input opens the AsyncNode bound to the named input port.
func (a *Action) Input(portName string) (*AsyncNode, error) {
	if a == nil || a.raw == nil {
		return nil, NewError(CodeFailedPrecondition, "action is closed")
	}
	raw, st := a.raw.Input(portName)
	if err := statusToErr(st); err != nil {
		return nil, err
	}
	return &AsyncNode{raw: raw}, nil
}

// Output opens the AsyncNode bound to the named output port.
func (a *Action) Output(portName string) (*AsyncNode, error) {
	if a == nil || a.raw == nil {
		return nil, NewError(CodeFailedPrecondition, "action is closed")
	}
	raw, st := a.raw.Output(portName)
	if err := statusToErr(st); err != nil {
		return nil, err
	}
	return &AsyncNode{raw: raw}, nil
}

// Run starts the action locally.
func (a *Action) Run(ctx context.Context) error {
	if a == nil || a.raw == nil {
		return NewError(CodeFailedPrecondition, "action is closed")
	}
	if ctx != nil && ctx.Err() != nil {
		return StatusFromError(ctx.Err()).Err()
	}
	return statusToErr(a.raw.Run())
}

// Call dispatches the action over its bound stream and waits for transport acceptance.
func (a *Action) Call(ctx context.Context) error {
	if a == nil || a.raw == nil {
		return NewError(CodeFailedPrecondition, "action is closed")
	}
	fut, st := a.raw.CallTry(ctx)
	if err := statusToErr(st); err != nil {
		if fut != nil {
			fut.Close()
		}
		return err
	}
	if fut == nil {
		return nil
	}
	defer fut.Close()
	return statusToErr(fut.Await(ctx))
}

// WaitForDispatch waits for peer admission and returns the peer's dispatch status separately
// from any outer transport or wait error.
func (a *Action) WaitForDispatch(ctx context.Context) (Status, error) {
	if a == nil || a.raw == nil {
		return Status{}, NewError(CodeFailedPrecondition, "action is closed")
	}
	inner, fut, outer := a.raw.WaitForDispatchTry(ctx)
	if err := statusToErr(outer); err != nil {
		if fut != nil {
			fut.Close()
		}
		return Status{}, err
	}
	if fut == nil {
		return statusFromCAPI(inner), nil
	}
	defer fut.Close()
	inner, outer = fut.Await(ctx)
	if err := statusToErr(outer); err != nil {
		return Status{}, err
	}
	return statusFromCAPI(inner), nil
}

// Wait waits for the action's final execution status.
func (a *Action) Wait(ctx context.Context) error {
	if a == nil || a.raw == nil {
		return NewError(CodeFailedPrecondition, "action is closed")
	}
	fut, st := a.raw.WaitTry(ctx)
	if err := statusToErr(st); err != nil {
		if fut != nil {
			fut.Close()
		}
		return err
	}
	if fut == nil {
		return nil
	}
	defer fut.Close()
	return statusToErr(fut.Await(ctx))
}

// WaitForCleanup waits for all native port and handler cleanup associated with the action.
func (a *Action) WaitForCleanup(ctx context.Context) error {
	if a == nil || a.raw == nil {
		return NewError(CodeFailedPrecondition, "action is closed")
	}
	fut, st := a.raw.WaitForCleanupTry(ctx)
	if err := statusToErr(st); err != nil {
		if fut != nil {
			fut.Close()
		}
		return err
	}
	if fut == nil {
		return nil
	}
	defer fut.Close()
	return statusToErr(fut.Await(ctx))
}

// Cancel requests cooperative cancellation of the action.
func (a *Action) Cancel() error {
	if a == nil || a.raw == nil {
		return NewError(CodeFailedPrecondition, "action is closed")
	}
	return statusToErr(a.raw.Cancel())
}

// Close releases the action handle. Close is idempotent.
func (a *Action) Close() error {
	if a != nil && a.raw != nil {
		a.raw.Close()
	}
	return nil
}
