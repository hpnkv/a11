/*
 * Copyright 2026 The A11 Authors
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#ifndef A11_C_API_A11_C_API_H_
#define A11_C_API_A11_C_API_H_

#include "a11/c_api/concurrency.h"
#include "a11/c_api/core.h"
#include "a11/c_api/io.h"

#if defined(A11_C_API_WITH_RUNTIME)
#include "a11/c_api/actions.h"
#include "a11/c_api/data.h"
#include "a11/c_api/flow.h"
#include "a11/c_api/net.h"
#include "a11/c_api/nodes.h"
#include "a11/c_api/sdk.h"
#include "a11/c_api/service.h"
#include "a11/c_api/stores.h"
#endif

#endif  // A11_C_API_A11_C_API_H_
