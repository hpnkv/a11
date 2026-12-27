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

#if canImport(WebKit)
import A11C
import Foundation
import WebKit
#if canImport(UIKit)
import UIKit
#elseif canImport(AppKit)
import AppKit
#endif

private struct WebRenderOutcome: Sendable {
  let statusCode: Int32
  let finalURL: String
  let html: String
  let text: String
  let imagePNG: Data
  let imageWidth: Int32
  let imageHeight: Int32
}

private final class RenderResultBox: @unchecked Sendable {
  let semaphore = DispatchSemaphore(value: 0)
  var outcome: WebRenderOutcome?
}

@MainActor
private final class WebRenderSession: NSObject, WKNavigationDelegate {
  private let maxRedirects: Int
  private var redirectCount: Int = 0
  private var statusCode: Int32 = 200
  private var continuation: CheckedContinuation<Int32, Error>?

  init(maxRedirects: Int) {
    self.maxRedirects = max(0, maxRedirects)
  }

  func load(
    webView: WKWebView,
    request: URLRequest,
    timeoutMillis: Int64
  ) async throws -> Int32 {
    try await withCheckedThrowingContinuation { (cont: CheckedContinuation<Int32, Error>) in
      self.continuation = cont
      let effectiveMs = max(100, timeoutMillis)
      let timeoutItem = DispatchWorkItem { [weak self, weak webView] in
        MainActor.assumeIsolated {
          guard let self, let pending = self.continuation else { return }
          self.continuation = nil
          webView?.stopLoading()
          pending.resume(
            throwing: A11Status(code: .deadlineExceeded, message: "Web render timed out")
          )
        }
      }
      DispatchQueue.main.asyncAfter(
        deadline: .now() + .milliseconds(Int(min(effectiveMs, Int64(Int.max)))),
        execute: timeoutItem
      )
      webView.navigationDelegate = self
      webView.load(request)
    }
  }

  private func finish(_ result: Result<Int32, Error>) {
    guard let cont = continuation else { return }
    continuation = nil
    cont.resume(with: result)
  }

  func webView(
    _ webView: WKWebView,
    decidePolicyFor navigationAction: WKNavigationAction,
    decisionHandler: @escaping @MainActor (WKNavigationActionPolicy) -> Void
  ) {
    guard let scheme = navigationAction.request.url?.scheme?.lowercased(),
          scheme == "http" || scheme == "https"
    else {
      decisionHandler(.cancel)
      finish(.failure(A11Status(code: .invalidArgument, message: "Blocked non-HTTP URL scheme")))
      return
    }
    if navigationAction.navigationType == .other,
       navigationAction.targetFrame?.isMainFrame == true,
       webView.url != nil,
       webView.url != navigationAction.request.url
    {
      redirectCount += 1
      if redirectCount > maxRedirects {
        decisionHandler(.cancel)
        finish(.failure(A11Status(code: .outOfRange, message: "Redirect limit exceeded")))
        return
      }
    }
    decisionHandler(.allow)
  }

  func webView(
    _ webView: WKWebView,
    decidePolicyFor navigationResponse: WKNavigationResponse,
    decisionHandler: @escaping @MainActor (WKNavigationResponsePolicy) -> Void
  ) {
    if navigationResponse.isForMainFrame,
       let http = navigationResponse.response as? HTTPURLResponse
    {
      statusCode = Int32(http.statusCode)
    }
    decisionHandler(.allow)
  }

  func webView(_ webView: WKWebView, didFinish navigation: WKNavigation!) {
    finish(.success(statusCode))
  }

  func webView(
    _ webView: WKWebView,
    didFail navigation: WKNavigation!,
    withError error: Error
  ) {
    finish(.failure(error))
  }

  func webView(
    _ webView: WKWebView,
    didFailProvisionalNavigation navigation: WKNavigation!,
    withError error: Error
  ) {
    finish(.failure(error))
  }

  func webViewWebContentProcessDidTerminate(_ webView: WKWebView) {
    finish(.failure(A11Status(code: .unavailable, message: "Web content process terminated")))
  }
}

private func isAllowedWebURL(_ url: URL) -> Bool {
  guard let scheme = url.scheme?.lowercased() else { return false }
  return scheme == "http" || scheme == "https"
}

private func initOwnedString(
  _ dst: UnsafeMutablePointer<a11_owned_string_t>,
  from string: String
) -> Bool {
  let st = withCStringView(string) { view in
    a11_owned_string_init(view, dst)
  }
  if a11_status_is_ok(st) { return true }
  var mutable = st
  a11_status_destroy(&mutable)
  return false
}

private func initOwnedString(
  _ dst: UnsafeMutablePointer<a11_owned_string_t>,
  from data: Data
) -> Bool {
  let st = data.withUnsafeBytes { rawBuf -> a11_status_t in
    let ptr = rawBuf.baseAddress?.assumingMemoryBound(to: CChar.self)
    return a11_owned_string_init(a11_string_view_t(data: ptr, size: rawBuf.count), dst)
  }
  if a11_status_is_ok(st) { return true }
  var mutable = st
  a11_status_destroy(&mutable)
  return false
}

private func platformWebRenderTrampoline(
  urlView: a11_string_view_t,
  userAgentView: a11_string_view_t,
  maxRedirects: Int32,
  timeoutMillis: Int64,
  includeImage: Bool,
  outResult: UnsafeMutablePointer<a11_web_render_result_t>,
  userCtx: UnsafeMutableRawPointer?
) -> Int32 {
  _ = userCtx
  let urlString = stringFromView(urlView)
  guard let url = URL(string: urlString), isAllowedWebURL(url) else {
    return 1
  }
  // Blocking the main thread would deadlock the @MainActor WKWebView hop.
  if Thread.isMainThread {
    return 1
  }
  let userAgent = stringFromView(userAgentView)
  let effectiveTimeoutMs = timeoutMillis > 0 ? timeoutMillis : 15_000
  let box = RenderResultBox()

  Task { @MainActor in
    defer { box.semaphore.signal() }
    box.outcome = try? await A11WebRenderer.renderOnMainActor(
      url: url,
      userAgent: userAgent,
      maxRedirects: Int(maxRedirects),
      timeoutMillis: effectiveTimeoutMs,
      includeImage: includeImage
    )
  }

  let waitResult = box.semaphore.wait(
    timeout: .now() + .milliseconds(Int(min(effectiveTimeoutMs + 500, Int64(Int.max))))
  )
  guard waitResult == .success, let outcome = box.outcome else {
    return 1
  }

  outResult.pointee.status_code = outcome.statusCode
  outResult.pointee.image_width = outcome.imageWidth
  outResult.pointee.image_height = outcome.imageHeight
  outResult.pointee.image_tile_count = outcome.imagePNG.isEmpty ? 0 : 1

  guard initOwnedString(&outResult.pointee.final_url, from: outcome.finalURL),
        initOwnedString(&outResult.pointee.html, from: outcome.html),
        initOwnedString(&outResult.pointee.text, from: outcome.text),
        initOwnedString(&outResult.pointee.image_png, from: outcome.imagePNG)
  else {
    return 1
  }
  return 0
}

/// Platform `WKWebView` renderer backing `a11_render_web_page` on iOS and macOS.
@MainActor
public final class A11WebRenderer {
  public static func install() {
    a11_set_platform_web_renderer(platformWebRenderTrampoline, nil)
  }

  public static func uninstall() {
    a11_set_platform_web_renderer(nil, nil)
  }

  fileprivate static func renderOnMainActor(
    url: URL,
    userAgent: String,
    maxRedirects: Int,
    timeoutMillis: Int64,
    includeImage: Bool
  ) async throws -> WebRenderOutcome {
    guard isAllowedWebURL(url) else {
      throw A11Status(code: .invalidArgument, message: "Only http and https URLs are allowed")
    }
    let config = WKWebViewConfiguration()
    config.websiteDataStore = .nonPersistent()
    let webView = WKWebView(frame: CGRect(x: 0, y: 0, width: 1280, height: 720), configuration: config)
    if !userAgent.isEmpty {
      webView.customUserAgent = userAgent
    }
    defer {
      webView.stopLoading()
      webView.navigationDelegate = nil
    }

    var request = URLRequest(url: url)
    request.timeoutInterval = Double(max(1, timeoutMillis)) / 1000.0

    let session = WebRenderSession(maxRedirects: maxRedirects)
    let statusCode = try await session.load(
      webView: webView,
      request: request,
      timeoutMillis: timeoutMillis
    )

    let html =
      (try? await webView.evaluateJavaScript(
        "document.documentElement ? document.documentElement.outerHTML : ''"
      ) as? String) ?? ""
    let text =
      (try? await webView.evaluateJavaScript(
        "document.body ? document.body.innerText : ''"
      ) as? String) ?? ""

    var pngData = Data()
    var width: Int32 = 0
    var height: Int32 = 0
    if includeImage {
      #if canImport(UIKit)
      let (data, w, h): (Data, Int32, Int32) = await withCheckedContinuation { cont in
        webView.takeSnapshot(with: nil) { image, _ in
          if let image, let png = image.pngData() {
            cont.resume(
              returning: (
                png,
                Int32(image.size.width * image.scale),
                Int32(image.size.height * image.scale)
              )
            )
          } else {
            cont.resume(returning: (Data(), 0, 0))
          }
        }
      }
      pngData = data
      width = w
      height = h
      #elseif canImport(AppKit)
      let (data, w, h): (Data, Int32, Int32) = await withCheckedContinuation { cont in
        webView.takeSnapshot(with: nil) { image, _ in
          if let image,
             let tiff = image.tiffRepresentation,
             let rep = NSBitmapImageRep(data: tiff),
             let png = rep.representation(using: .png, properties: [:])
          {
            cont.resume(returning: (png, Int32(rep.pixelsWide), Int32(rep.pixelsHigh)))
          } else {
            cont.resume(returning: (Data(), 0, 0))
          }
        }
      }
      pngData = data
      width = w
      height = h
      #endif
    }

    return WebRenderOutcome(
      statusCode: statusCode,
      finalURL: webView.url?.absoluteString ?? url.absoluteString,
      html: html,
      text: text,
      imagePNG: pngData,
      imageWidth: width,
      imageHeight: height
    )
  }
}
#endif
