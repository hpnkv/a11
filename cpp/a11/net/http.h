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

#ifndef A11_NET_HTTP_H_
#define A11_NET_HTTP_H_

#include "a11/net/http2.h"

namespace a11::net {
/** HTTP facades shared by HTTP/1.1, HTTP/2, and HTTP/3. */
using HttpClient = Http2Client;
using HttpServer = Http2Server;
using HttpOptions = Http2Options;
using HttpTlsOptions = Http2TlsOptions;
using HttpRequestBodyStream = Http2RequestBodyStream;
using HttpResponseStream = Http2ResponseStream;
using HttpDuplexStream = Http2DuplexStream;
using HttpResponseWriter = Http2ResponseWriter;
using HttpRequestHandler = Http2RequestHandler;
}  // namespace a11::net
#endif  // A11_NET_HTTP_H_
