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

import Foundation
import PackageDescription

let packageDir = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
let xcframeworkURL = packageDir.appendingPathComponent("swift/Artifacts/A11C.xcframework")
let useXCFramework = FileManager.default.fileExists(atPath: xcframeworkURL.path)

var targets: [Target] = []

if useXCFramework {
  targets.append(
    .binaryTarget(
      name: "A11C",
      path: "swift/Artifacts/A11C.xcframework"
    )
  )
} else {
  targets.append(
    .target(
      name: "A11C",
      path: "swift/Sources/A11C",
      publicHeadersPath: "include",
      cSettings: [
        .headerSearchPath("../../../cpp"),
        .define("A11_C_API_WITH_RUNTIME", to: "1"),
      ]
    )
  )
}

targets.append(
  .target(
    name: "A11",
    dependencies: ["A11C"],
    path: "swift/Sources/A11",
    resources: [
      .copy("PrivacyInfo.xcprivacy")
    ],
    swiftSettings: [
      .enableUpcomingFeature("StrictConcurrency"),
    ],
    linkerSettings: [
      .linkedFramework("Security", .when(platforms: [.iOS, .macOS])),
      .linkedFramework("AVFoundation", .when(platforms: [.iOS, .macOS])),
      .linkedFramework("AudioToolbox", .when(platforms: [.iOS, .macOS])),
      .linkedFramework("CoreAudio", .when(platforms: [.iOS, .macOS])),
      .linkedFramework("WebKit", .when(platforms: [.iOS, .macOS])),
      .linkedLibrary("z"),
      .linkedLibrary("c++"),
    ]
  )
)

targets.append(
  .testTarget(
    name: "A11Tests",
    dependencies: ["A11"],
    path: "swift/Tests/A11Tests",
    swiftSettings: [
      .enableUpcomingFeature("StrictConcurrency"),
    ]
  )
)

let package = Package(
  name: "A11",
  platforms: [
    .iOS("17.4"),
    .macOS("14.4"),
  ],
  products: [
    .library(name: "A11", targets: ["A11"]),
  ],
  targets: targets
)
