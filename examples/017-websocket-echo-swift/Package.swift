// swift-tools-version: 6.0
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

import PackageDescription

let package = Package(
  name: "websocket-echo-swift",
  platforms: [
    .macOS("14.4"),
  ],
  dependencies: [
    .package(name: "A11", path: "../.."),
  ],
  targets: [
    .executableTarget(
      name: "websocket-echo-swift",
      dependencies: [
        .product(name: "A11", package: "A11"),
      ],
      path: "Sources",
      swiftSettings: [
        .enableUpcomingFeature("StrictConcurrency"),
      ]
    ),
  ]
)
