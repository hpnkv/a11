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

#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>
#import <WebKit/WebKit.h>

#include "sdk/http/render/web_render.h"

#include <atomic>
#include <chrono>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <absl/status/status.h>
#include <absl/status/statusor.h>
#include <absl/strings/str_cat.h>
#include <absl/time/clock.h>
#include <absl/time/time.h>

#include "thread/boost_primitives.h"

@interface A11IosWebRenderDelegate : NSObject <WKNavigationDelegate>
@property(nonatomic, assign) int redirectCount;
@property(nonatomic, assign) int maxRedirects;
@property(nonatomic, assign) int statusCode;
@property(nonatomic, copy) NSString* finalUrl;
@property(nonatomic, strong) NSMutableArray<NSArray<NSString*>*>* responseHeaders;
@property(nonatomic, copy) void (^onResponse)(void);
@property(nonatomic, copy) void (^onFinish)(NSError* _Nullable error);
@end

@implementation A11IosWebRenderDelegate

- (instancetype)init {
  if ((self = [super init])) {
    _responseHeaders = [[NSMutableArray alloc] init];
  }
  return self;
}

- (void)webView:(WKWebView*)webView
    decidePolicyForNavigationAction:(WKNavigationAction*)navigationAction
                    decisionHandler:(void (^)(WKNavigationActionPolicy))decisionHandler {
  if (navigationAction.navigationType == WKNavigationTypeOther &&
      self.redirectCount > self.maxRedirects) {
    decisionHandler(WKNavigationActionPolicyCancel);
    if (self.onFinish) {
      self.onFinish([NSError errorWithDomain:@"a11.web_render"
                                        code:1
                                    userInfo:@{
                                      NSLocalizedDescriptionKey : @"Too many redirects"
                                    }]);
    }
    return;
  }
  decisionHandler(WKNavigationActionPolicyAllow);
}

- (void)webView:(WKWebView*)webView
    decidePolicyForNavigationResponse:(WKNavigationResponse*)navigationResponse
                      decisionHandler:
                          (void (^)(WKNavigationResponsePolicy))decisionHandler {
  if ([navigationResponse.response isKindOfClass:[NSHTTPURLResponse class]]) {
    NSHTTPURLResponse* http = (NSHTTPURLResponse*)navigationResponse.response;
    self.statusCode = static_cast<int>(http.statusCode);
    self.finalUrl = http.URL.absoluteString ?: @"";
    [self.responseHeaders removeAllObjects];
    NSDictionary* fields = http.allHeaderFields;
    for (id key in fields) {
      NSString* k = [key description];
      NSString* v = [[fields objectForKey:key] description];
      if (k != nil && v != nil) {
        [self.responseHeaders addObject:@[ k, v ]];
      }
    }
    if (self.onResponse) {
      self.onResponse();
    }
  }
  decisionHandler(WKNavigationResponsePolicyAllow);
}

- (void)webView:(WKWebView*)webView
    didReceiveServerRedirectForProvisionalNavigation:(WKNavigation*)navigation {
  self.redirectCount += 1;
}

- (void)webView:(WKWebView*)webView didFinishNavigation:(WKNavigation*)navigation {
  if (self.finalUrl.length == 0 && webView.URL != nil) {
    self.finalUrl = webView.URL.absoluteString ?: @"";
  }
  if (self.onFinish) {
    self.onFinish(nil);
  }
}

- (void)webView:(WKWebView*)webView
    didFailNavigation:(WKNavigation*)navigation
            withError:(NSError*)error {
  if (self.onFinish) {
    self.onFinish(error);
  }
}

- (void)webView:(WKWebView*)webView
    didFailProvisionalNavigation:(WKNavigation*)navigation
                       withError:(NSError*)error {
  if (self.onFinish) {
    self.onFinish(error);
  }
}

@end

namespace a11::sdk::http::internal {

absl::StatusOr<WebRenderResult> RenderWebPageIos(
    const WebRenderRequest& request) {
  if (request.url.empty()) {
    return absl::InvalidArgumentError("web-render URL must not be empty");
  }
  struct RenderState {
    thread::Mutex mu;
    thread::CondVar cv;
    bool done ABSL_GUARDED_BY(mu) = false;
    absl::StatusOr<WebRenderResult> result ABSL_GUARDED_BY(mu) =
        absl::DeadlineExceededError("web-render timed out");
  };
  auto state = std::make_shared<RenderState>();
  const WebRenderRequest req_copy = request;

  dispatch_async(dispatch_get_main_queue(), ^{
    @autoreleasepool {
      NSString* urlStr = [[NSString alloc] initWithBytes:req_copy.url.data()
                                                  length:req_copy.url.size()
                                                encoding:NSUTF8StringEncoding];
      NSURL* url = urlStr != nil ? [NSURL URLWithString:urlStr] : nil;
      if (url == nil) {
        thread::MutexLock lock(&state->mu);
        state->result = absl::InvalidArgumentError("Invalid URL");
        state->done = true;
        state->cv.SignalAll();
        return;
      }

      WKWebViewConfiguration* config = [[WKWebViewConfiguration alloc] init];
      config.websiteDataStore = [WKWebsiteDataStore nonPersistentDataStore];
      WKWebView* webView =
          [[WKWebView alloc] initWithFrame:CGRectMake(0, 0, 1280, 720)
                             configuration:config];
      if (!req_copy.user_agent.empty()) {
        webView.customUserAgent =
            [[NSString alloc] initWithBytes:req_copy.user_agent.data()
                                     length:req_copy.user_agent.size()
                                   encoding:NSUTF8StringEncoding];
      }

      A11IosWebRenderDelegate* delegate = [[A11IosWebRenderDelegate alloc] init];
      delegate.maxRedirects = req_copy.max_redirects;
      webView.navigationDelegate = delegate;

      auto finish = ^(absl::StatusOr<WebRenderResult> outcome) {
        webView.navigationDelegate = nil;
        [webView stopLoading];
        thread::MutexLock lock(&state->mu);
        if (!state->done) {
          state->result = std::move(outcome);
          state->done = true;
          state->cv.SignalAll();
        }
      };

      delegate.onResponse = ^{
        if (req_copy.response_observer != nullptr) {
          WebRenderResponse resp;
          resp.status_code = delegate.statusCode;
          if (delegate.finalUrl != nil) {
            resp.final_url = [delegate.finalUrl UTF8String];
          }
          for (NSArray<NSString*>* pair in delegate.responseHeaders) {
            resp.headers.emplace_back([pair[0] UTF8String],
                                      [pair[1] UTF8String]);
          }
          (void)req_copy.response_observer->OnResponse(resp);
        }
      };

      __block A11IosWebRenderDelegate* retainedDelegate = delegate;
      delegate.onFinish = ^(NSError* _Nullable error) {
        if (error != nil) {
          finish(absl::UnavailableError(
              [error.localizedDescription UTF8String] ?: "WKWebView failed"));
          retainedDelegate = nil;
          return;
        }
        [webView evaluateJavaScript:
                     @"JSON.stringify({html: document.documentElement ? "
                      "document.documentElement.outerHTML : '', text: "
                      "document.body ? document.body.innerText : ''})"
                  completionHandler:^(id _Nullable value, NSError* _Nullable jsErr) {
                    WebRenderResult out;
                    out.status_code = retainedDelegate.statusCode;
                    if (retainedDelegate.finalUrl != nil) {
                      out.final_url = [retainedDelegate.finalUrl UTF8String];
                    } else if (webView.URL != nil) {
                      out.final_url = [webView.URL.absoluteString UTF8String];
                    }
                    for (NSArray<NSString*>* pair in retainedDelegate.responseHeaders) {
                      out.headers.emplace_back([pair[0] UTF8String],
                                               [pair[1] UTF8String]);
                    }
                    if (jsErr == nil && [value isKindOfClass:[NSString class]]) {
                      NSData* data =
                          [(NSString*)value dataUsingEncoding:NSUTF8StringEncoding];
                      NSDictionary* dict =
                          data != nil
                              ? [NSJSONSerialization JSONObjectWithData:data
                                                                options:0
                                                                  error:nil]
                              : nil;
                      if ([dict isKindOfClass:[NSDictionary class]]) {
                        NSString* html = dict[@"html"];
                        NSString* text = dict[@"text"];
                        if ([html isKindOfClass:[NSString class]]) {
                          out.html = [html UTF8String];
                          if (out.html.size() > req_copy.max_body_bytes) {
                            out.html.resize(req_copy.max_body_bytes);
                          }
                        }
                        if ([text isKindOfClass:[NSString class]]) {
                          out.text = [text UTF8String];
                        }
                      }
                    }
                    if (req_copy.include_image) {
                      WKSnapshotConfiguration* snapCfg =
                          [[WKSnapshotConfiguration alloc] init];
                      [webView takeSnapshotWithConfiguration:snapCfg
                                           completionHandler:^(
                                               UIImage* _Nullable image,
                                               NSError* _Nullable) {
                                             WebRenderResult finalOut = std::move(out);
                                             if (image != nil) {
                                               NSData* png =
                                                   UIImagePNGRepresentation(image);
                                               if (png != nil &&
                                                   png.length <=
                                                       req_copy.max_image_bytes) {
                                                 finalOut.image_png.assign(
                                                     static_cast<const char*>(
                                                         png.bytes),
                                                     png.length);
                                                 finalOut.image_width =
                                                     static_cast<int>(
                                                         image.size.width *
                                                         image.scale);
                                                 finalOut.image_height =
                                                     static_cast<int>(
                                                         image.size.height *
                                                         image.scale);
                                                 finalOut.image_tile_count = 1;
                                               }
                                             }
                                             finish(std::move(finalOut));
                                             retainedDelegate = nil;
                                           }];
                    } else {
                      finish(std::move(out));
                      retainedDelegate = nil;
                    }
                  }];
      };

      NSMutableURLRequest* urlReq =
          [[NSMutableURLRequest alloc] initWithURL:url];
      for (const auto& [k, v] : req_copy.headers) {
        NSString* hk = [[NSString alloc] initWithBytes:k.data()
                                                length:k.size()
                                              encoding:NSUTF8StringEncoding];
        NSString* hv = [[NSString alloc] initWithBytes:v.data()
                                                length:v.size()
                                              encoding:NSUTF8StringEncoding];
        if (hk != nil && hv != nil) {
          [urlReq setValue:hv forHTTPHeaderField:hk];
        }
      }
      [webView loadRequest:urlReq];
    }
  });

  thread::MutexLock lock(&state->mu);
  while (!state->done) {
    if (request.deadline == absl::InfiniteFuture()) {
      state->cv.Wait(&state->mu);
    } else if (state->cv.WaitWithDeadline(&state->mu, request.deadline)) {
      state->done = true;
      return absl::DeadlineExceededError("iOS WKWebView render timed out");
    }
  }
  return state->result;
}

}  // namespace a11::sdk::http::internal
