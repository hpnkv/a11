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

//! Native Flow language service and interpreter bindings.

use std::ptr;
use std::time::Duration;

use crate::actions::ActionRegistry;
use crate::error::{check_status, Error};
use crate::future::Int64Future;
use crate::net::WireStream;
use crate::service::Session;
use crate::util::{duration_to_nanos, owned_string_into_string, sv};

/// Registers Flow standard actions on `registry` scoped to `root_dir`.
pub fn register_flow_actions(
    registry: &ActionRegistry,
    root_dir: &str,
    writable: bool,
) -> Result<(), Error> {
    check_status(unsafe {
        a11_sys::a11_register_flow_actions(registry.as_raw_mut(), sv(root_dir), writable)
    })
}

/// Processes a Flow JSON tooling request (`check`, `format`, `inspect`, etc.)
/// through the native Flow language service and returns the JSON response.
pub fn service_handle(request_json: &str) -> Result<String, Error> {
    let mut out = a11_sys::a11_owned_string_t::default();
    check_status(unsafe { a11_sys::a11_flow_service_handle(sv(request_json), &mut out) })?;
    Ok(unsafe { owned_string_into_string(&mut out) })
}

/// Runs a Flow program asynchronously on A11's native interpreter and resolves
/// to its integer exit code.
#[allow(clippy::too_many_arguments)]
pub fn run(
    source_text: &str,
    source_name: &str,
    registry: Option<&ActionRegistry>,
    root_dir: &str,
    writable: bool,
    dispatch_stream: Option<&WireStream>,
    session: Option<&Session>,
    timeout: Option<Duration>,
) -> Result<Int64Future, Error> {
    let mut fut = a11_sys::a11_future_int64_t::default();
    let timeout_nanos = timeout.map_or(0, duration_to_nanos);
    check_status(unsafe {
        a11_sys::a11_flow_interpreter_run(
            sv(source_text),
            sv(source_name),
            registry.map_or(ptr::null(), ActionRegistry::as_raw),
            sv(root_dir),
            writable,
            dispatch_stream.map_or(ptr::null(), WireStream::as_raw),
            session.map_or(ptr::null(), Session::as_raw),
            timeout_nanos,
            &mut fut,
        )
    })?;
    Ok(unsafe { Int64Future::from_raw(fut) })
}
