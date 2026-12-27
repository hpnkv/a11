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
#if canImport(UIKit)
import UIKit
#endif

/// App-provided storage roots keeping durable state separate from caches.
public struct A11AppRoots: Sendable, Equatable {
  public let durableDirectory: URL
  public let cacheDirectory: URL
  public let temporaryDirectory: URL

  public init(durableDirectory: URL, cacheDirectory: URL, temporaryDirectory: URL) {
    self.durableDirectory = durableDirectory
    self.cacheDirectory = cacheDirectory
    self.temporaryDirectory = temporaryDirectory
  }

  public static func defaultRoots(appSubdirectory: String = "a11") throws -> A11AppRoots {
    let fm = FileManager.default
    let appSupport = try fm.url(
      for: .applicationSupportDirectory,
      in: .userDomainMask,
      appropriateFor: nil,
      create: true
    ).appendingPathComponent(appSubdirectory, isDirectory: true)
    var caches = try fm.url(
      for: .cachesDirectory,
      in: .userDomainMask,
      appropriateFor: nil,
      create: true
    ).appendingPathComponent(appSubdirectory, isDirectory: true)
    var tmp = fm.temporaryDirectory.appendingPathComponent(appSubdirectory, isDirectory: true)
    for dir in [appSupport, caches, tmp] {
      try fm.createDirectory(at: dir, withIntermediateDirectories: true)
    }
    var excluded = URLResourceValues()
    excluded.isExcludedFromBackup = true
    try caches.setResourceValues(excluded)
    try tmp.setResourceValues(excluded)
    return A11AppRoots(
      durableDirectory: appSupport,
      cacheDirectory: caches,
      temporaryDirectory: tmp
    )
  }
}

/// Observes application lifecycle events and pauses or resumes the fiber watchdog.
public final class A11Lifecycle: @unchecked Sendable {
  private let lock = NSLock()
  private let watchdogSeconds: UInt32
  private let onBackground: (@Sendable () -> Void)?
  private let onForeground: (@Sendable () -> Void)?
  private let onMemoryWarning: (@Sendable () -> Void)?
  private var observers: [NSObjectProtocol] = []

  public init(
    watchdogSeconds: UInt32 = 0,
    onBackground: (@Sendable () -> Void)? = nil,
    onForeground: (@Sendable () -> Void)? = nil,
    onMemoryWarning: (@Sendable () -> Void)? = nil
  ) {
    self.watchdogSeconds = watchdogSeconds
    self.onBackground = onBackground
    self.onForeground = onForeground
    self.onMemoryWarning = onMemoryWarning
  }

  deinit {
    stop()
  }

  public func start() {
    #if canImport(UIKit)
    lock.withLock {
      guard observers.isEmpty else { return }
      let center = NotificationCenter.default
      let bgCallback = onBackground
      let fgCallback = onForeground
      let memCallback = onMemoryWarning
      let resumeSeconds = watchdogSeconds

      let bgToken = center.addObserver(
        forName: UIApplication.didEnterBackgroundNotification,
        object: nil,
        queue: nil
      ) { _ in
        A11Runtime.setFiberWatchdog(seconds: 0)
        bgCallback?()
      }
      let fgToken = center.addObserver(
        forName: UIApplication.willEnterForegroundNotification,
        object: nil,
        queue: nil
      ) { _ in
        A11Runtime.setFiberWatchdog(seconds: resumeSeconds)
        fgCallback?()
      }
      let memToken = center.addObserver(
        forName: UIApplication.didReceiveMemoryWarningNotification,
        object: nil,
        queue: nil
      ) { _ in
        memCallback?()
      }
      observers = [bgToken, fgToken, memToken]
    }
    #endif
  }

  public func stop() {
    let toRemove: [NSObjectProtocol] = lock.withLock {
      let existing = observers
      observers.removeAll()
      return existing
    }
    let center = NotificationCenter.default
    for token in toRemove {
      center.removeObserver(token)
    }
  }
}

/// Coordinates security-scoped URL grants for file and search operations.
public func withSecurityScopedAccess<R>(_ url: URL, _ body: (URL) throws -> R) rethrows -> R {
  let granted = url.startAccessingSecurityScopedResource()
  defer {
    if granted {
      url.stopAccessingSecurityScopedResource()
    }
  }
  return try body(url)
}
