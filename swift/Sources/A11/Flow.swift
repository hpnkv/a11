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

import A11C
import Foundation

public enum A11Flow {
  /// Sends one JSON request to the shared native Flow language service.
  public static func serviceRequest(json: String) throws -> String {
    var out = a11_owned_string_t()
    try withCStringView(json) { view in
      try checkStatus(a11_flow_service_handle(view, &out))
    }
    defer { a11_owned_string_destroy(&out) }
    return stringFromView(a11_owned_string_view(&out))
  }

  /// Compiles and runs a Flow program asynchronously on A11 fibers.
  public static func run(
    source: String,
    name: String = "<memory>",
    registry: A11ActionRegistry? = nil,
    rootDir: String = "",
    writable: Bool = false,
    dispatchStream: A11WireStream? = nil,
    session: A11Session? = nil,
    timeoutNanos: Int64 = 0
  ) async throws -> Int64 {
    var fut = a11_future_int64_t()
    let regCopy = registry?.raw
    let stCopy = dispatchStream?.raw
    let sessCopy = session?.raw
    try withCStringView(source) { srcView in
      try withCStringView(name) { nameView in
        try withCStringView(rootDir) { rootView in
          try withOptionalCPointer(regCopy) { regPtr in
            try withOptionalCPointer(stCopy) { stPtr in
              try withOptionalCPointer(sessCopy) { sessPtr in
                try checkStatus(
                  a11_flow_interpreter_run(
                    srcView,
                    nameView,
                    regPtr,
                    rootView,
                    writable,
                    stPtr,
                    sessPtr,
                    timeoutNanos,
                    &fut
                  )
                )
              }
            }
          }
        }
      }
    }
    return try await awaitFutureInt64(fut)
  }
}
