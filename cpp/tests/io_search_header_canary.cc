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

#include "a11/io/atomic_file.h"
#include "a11/io/batch.h"
#include "a11/io/buffer.h"
#include "a11/io/bytes.h"
#include "a11/io/cache.h"
#include "a11/io/file.h"
#include "a11/io/native_transfer.h"
#include "a11/io/navigation.h"
#include "a11/io/record_buffer.h"
#include "a11/io/source.h"
#if !defined(A11_CANARY_IO_ONLY)
#include "a11/search/git_tree.h"
#include "a11/search/index.h"
#include "a11/search/index_budget.h"
#include "a11/search/indexing.h"
#include "a11/search/keys.h"
#include "a11/search/query.h"
#include "a11/search/scan.h"
#include "a11/search/tree.h"
#endif
#include "a11/concurrency/blocking_pool.h"
#include "a11/io/internal/windows_path.h"
#include "a11/io/shm/manager.h"
