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

//! Safe integration tests for the `a11` crate (zero `unsafe` code).

#![forbid(unsafe_code)]

use std::collections::{BTreeMap, VecDeque};
use std::future::Future;
use std::path::PathBuf;
use std::pin::Pin;
use std::sync::atomic::{AtomicBool, AtomicUsize, Ordering};
use std::sync::{Arc, Condvar, Mutex};
use std::task::{Context, Poll, Wake, Waker};
use std::thread;
use std::time::{Duration, Instant, SystemTime, UNIX_EPOCH};

use a11::{
    abi_info, audio, chunk_to_status, features, fiber_report, flow, handle_counters, obs, on_fiber,
    schedule, search, serial_tags, sleep_for, status_to_chunk, submit_task, Action, ActionRegistry,
    ActionSchema, ActionSpawner, AsyncNode, BlockingPool, BoxFuture, Buffer, BufferBuilder,
    CancellationSource, Chunk, CompressionAlgorithm, Error, Http2Client, Http2ClientFuture,
    HttpSseServer, Int64Future, NodeMap, Notification, OptionalChunkFuture,
    OptionalWireMessageFuture, PutBytesItem, RedisClient, Semaphore, SemaphorePermit,
    SemaphorePermitFuture, Service, ServiceCallbacks, Session, SessionCallbacks, SessionWithRecv,
    SignallingService, SqliteChunkStoreFactory, Status, StatusCode, StatusFuture, Strand,
    TaskGroup, TaskGroupPolicy, TcpServer, UdpServer, UnitFuture, UnitPromise, WebRtcServer,
    WebSocketServer, WebSocketSignallingServer, WireMessage, WireStream,
};

/* --- Pure-safe minimal executor & spawner (zero external crates) -------- */

struct ThreadSignal {
    notified: Mutex<bool>,
    cv: Condvar,
}

impl ThreadSignal {
    fn new() -> Arc<Self> {
        Arc::new(Self {
            notified: Mutex::new(false),
            cv: Condvar::new(),
        })
    }

    fn wait(&self) {
        let mut guard = self.notified.lock().unwrap();
        while !*guard {
            guard = self.cv.wait(guard).unwrap();
        }
        *guard = false;
    }
}

impl Wake for ThreadSignal {
    fn wake(self: Arc<Self>) {
        self.wake_by_ref();
    }

    fn wake_by_ref(self: &Arc<Self>) {
        let mut guard = self.notified.lock().unwrap();
        *guard = true;
        self.cv.notify_one();
    }
}

fn block_on<F: Future>(fut: F) -> F::Output {
    let signal = ThreadSignal::new();
    let waker = Waker::from(Arc::clone(&signal));
    let mut cx = Context::from_waker(&waker);
    let mut pinned = Box::pin(fut);
    loop {
        match pinned.as_mut().poll(&mut cx) {
            Poll::Ready(out) => return out,
            Poll::Pending => signal.wait(),
        }
    }
}

struct Task {
    fut: Mutex<Option<BoxFuture>>,
    queue: Arc<ExecutorQueue>,
}

struct ExecutorQueue {
    state: Mutex<(VecDeque<Arc<Task>>, bool)>,
    cv: Condvar,
}

impl Wake for Task {
    fn wake(self: Arc<Self>) {
        self.wake_by_ref();
    }

    fn wake_by_ref(self: &Arc<Self>) {
        let mut guard = self.queue.state.lock().unwrap();
        if !guard.1 {
            guard.0.push_back(Arc::clone(self));
            self.queue.cv.notify_one();
        }
    }
}

struct TestExecutor {
    queue: Arc<ExecutorQueue>,
    workers: Vec<thread::JoinHandle<()>>,
}

#[derive(Clone)]
struct TestSpawner {
    queue: Arc<ExecutorQueue>,
}

impl ActionSpawner for TestSpawner {
    fn spawn(&self, fut: BoxFuture) {
        let task = Arc::new(Task {
            fut: Mutex::new(Some(fut)),
            queue: Arc::clone(&self.queue),
        });
        let mut guard = self.queue.state.lock().unwrap();
        if !guard.1 {
            guard.0.push_back(task);
            self.queue.cv.notify_one();
        }
    }
}

impl TestExecutor {
    fn new(threads: usize) -> Self {
        let queue = Arc::new(ExecutorQueue {
            state: Mutex::new((VecDeque::new(), false)),
            cv: Condvar::new(),
        });
        let mut workers = Vec::with_capacity(threads);
        for _ in 0..threads {
            let q = Arc::clone(&queue);
            workers.push(thread::spawn(move || loop {
                let task = {
                    let mut guard = q.state.lock().unwrap();
                    while guard.0.is_empty() && !guard.1 {
                        guard = q.cv.wait(guard).unwrap();
                    }
                    if guard.1 && guard.0.is_empty() {
                        return;
                    }
                    guard.0.pop_front()
                };
                if let Some(task) = task {
                    let waker = Waker::from(Arc::clone(&task));
                    let mut cx = Context::from_waker(&waker);
                    let mut slot = task.fut.lock().unwrap();
                    if let Some(mut fut) = slot.take() {
                        if fut.as_mut().poll(&mut cx).is_pending() {
                            *slot = Some(fut);
                        }
                    }
                }
            }));
        }
        Self { queue, workers }
    }

    fn spawner(&self) -> TestSpawner {
        TestSpawner {
            queue: Arc::clone(&self.queue),
        }
    }
}

impl Drop for TestExecutor {
    fn drop(&mut self) {
        {
            let mut guard = self.queue.state.lock().unwrap();
            guard.1 = true;
            self.queue.cv.notify_all();
        }
        for handle in self.workers.drain(..) {
            let _ = handle.join();
        }
    }
}

/* --- Serializes handle-counter leak checks across tests ----------------- */

static SERIAL: Mutex<()> = Mutex::new(());

fn with_leak_check<F: FnOnce()>(f: F) {
    let _guard = SERIAL.lock().unwrap_or_else(|e| e.into_inner());
    let before = handle_counters().expect("handle_counters before").total();
    f();
    // Allow handler threads finishing promise.drop() right after set_ok().
    let deadline = Instant::now() + Duration::from_secs(2);
    loop {
        let after = handle_counters().expect("handle_counters after");
        if after.total() == before {
            return;
        }
        if Instant::now() >= deadline {
            panic!(
                "handle leak detected: before={before} after={} ({after:?})",
                after.total()
            );
        }
        thread::sleep(Duration::from_millis(5));
    }
}

fn repo_root() -> PathBuf {
    PathBuf::from(env!("CARGO_MANIFEST_DIR"))
        .join("..")
        .join("..")
}

fn temp_path(prefix: &str) -> PathBuf {
    let nanos = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .unwrap()
        .as_nanos();
    std::env::temp_dir().join(format!("{prefix}_{}_{nanos}", std::process::id()))
}

/* --- Minimal base64 & flat JSON helpers for testdata verification ------- */

fn decode_base64(input: &str) -> Vec<u8> {
    let mut out = Vec::new();
    let mut buf: u32 = 0;
    let mut bits: u32 = 0;
    for b in input.bytes() {
        let val = match b {
            b'A'..=b'Z' => (b - b'A') as u32,
            b'a'..=b'z' => (b - b'a' + 26) as u32,
            b'0'..=b'9' => (b - b'0' + 52) as u32,
            b'+' => 62,
            b'/' => 63,
            b'=' | b'\n' | b'\r' | b' ' | b'\t' => continue,
            other => panic!("unexpected base64 byte: {other}"),
        };
        buf = (buf << 6) | val;
        bits += 6;
        if bits >= 8 {
            bits -= 8;
            out.push(((buf >> bits) & 0xff) as u8);
        }
    }
    out
}

fn parse_json_string_map(json: &str, section: &str) -> BTreeMap<String, String> {
    let marker = format!("\"{section}\"");
    let start = json.find(&marker).expect("section present");
    let brace_start = json[start..].find('{').expect("section object") + start + 1;
    let brace_end = json[brace_start..].find('}').expect("section close") + brace_start;
    let body = &json[brace_start..brace_end];
    let mut map = BTreeMap::new();
    for line in body.lines() {
        let trimmed = line.trim().trim_end_matches(',');
        if trimmed.is_empty() {
            continue;
        }
        let mut parts = trimmed.splitn(2, ':');
        let k = parts.next().unwrap().trim().trim_matches('"').to_string();
        let v = parts.next().unwrap().trim().trim_matches('"').to_string();
        map.insert(k, v);
    }
    map
}

fn make_echo_schema() -> ActionSchema {
    let mut schema = ActionSchema::new("echo", "Rust echo action").unwrap();
    schema.add_input("in", "text", true, false).unwrap();
    schema.add_output("out", "text", true, false).unwrap();
    schema
}

fn register_async_echo(registry: &ActionRegistry, spawner: TestSpawner) {
    let schema = make_echo_schema();
    registry
        .register_async(&schema, spawner, |action: Action| async move {
            let input = action.input("in")?;
            let output = action.output("out")?;
            loop {
                match input.next_chunk(None)?.await? {
                    Some(chunk) => {
                        output.put(chunk, false)?.await?;
                    }
                    None => {
                        output.finalize(true, true)?.await?;
                        break;
                    }
                }
            }
            Ok(())
        })
        .unwrap();
}

fn register_sync_echo(registry: &ActionRegistry) {
    let schema = make_echo_schema();
    registry
        .register(&schema, |action: Action| {
            let input = action.input("in")?;
            let output = action.output("out")?;
            loop {
                match input.next_chunk(None)?.await_blocking(None)? {
                    Some(chunk) => {
                        output.put(chunk, false)?.await_blocking(None)?;
                    }
                    None => {
                        output.finalize(true, true)?.await_blocking(None)?;
                        break;
                    }
                }
            }
            Ok(())
        })
        .unwrap();
}

async fn run_echo_client(
    registry: &ActionRegistry,
    stream: &WireStream,
    messages: &[&str],
) -> Vec<String> {
    let node_map = NodeMap::new().unwrap();
    let session = Session::new(Some(&node_map), None, &[("x-client", b"rust")]).unwrap();
    assert!(!session.id().unwrap().is_empty());
    session.add_stream(stream, false).unwrap().await.unwrap();

    let action = registry
        .make_action("echo", "", Some(&node_map), Some(stream), Some(&session))
        .unwrap();
    assert!(!action.id().unwrap().is_empty());
    assert_eq!(action.name().unwrap(), "echo");

    let input = action.input("in").unwrap();
    let output = action.output("out").unwrap();
    assert!(!input.id().unwrap().is_empty());

    for msg in messages {
        input
            .put_bytes(msg.as_bytes(), serial_tags::media_types::TEXT, false)
            .unwrap()
            .await
            .unwrap();
    }
    input.finalize(false, true).unwrap().await.unwrap();

    action.call().unwrap().await.unwrap();
    let dispatch = action.wait_for_dispatch().unwrap().await.unwrap();
    assert!(dispatch.is_ok(), "dispatch failed: {dispatch}");

    let mut received = Vec::new();
    while let Some(chunk) = output
        .next_chunk(Some(Duration::from_secs(5)))
        .unwrap()
        .await
        .unwrap()
    {
        received.push(String::from_utf8(chunk.data().to_vec()).unwrap());
    }

    action.wait().unwrap().await.unwrap();
    action.wait_for_cleanup().unwrap().await.unwrap();
    drop(input);
    drop(output);
    drop(action);

    session.half_close().unwrap();
    session.done().unwrap().await.unwrap();
    received
}

/* --- Tests -------------------------------------------------------------- */

#[test]
fn send_sync_static_assertions() {
    fn assert_send<T: Send>() {}
    fn assert_send_sync<T: Send + Sync>() {}

    assert_send_sync::<Error>();
    assert_send_sync::<Status>();
    assert_send_sync::<Buffer>();
    assert_send_sync::<Chunk>();
    assert_send_sync::<WireMessage>();
    assert_send_sync::<ActionSchema>();
    assert_send_sync::<CancellationSource>();
    assert_send_sync::<BlockingPool>();
    assert_send_sync::<Strand>();
    assert_send_sync::<TaskGroup>();
    assert_send_sync::<Semaphore>();
    assert_send_sync::<SemaphorePermit>();
    assert_send_sync::<Notification>();
    assert_send_sync::<UnitPromise>();
    assert_send_sync::<SqliteChunkStoreFactory>();
    assert_send_sync::<RedisClient>();
    assert_send_sync::<NodeMap>();
    assert_send_sync::<AsyncNode>();
    assert_send_sync::<ActionRegistry>();
    assert_send_sync::<Action>();
    assert_send_sync::<WireStream>();
    assert_send_sync::<Session>();
    assert_send_sync::<SessionWithRecv>();
    assert_send_sync::<Service>();
    assert_send_sync::<WebSocketServer>();
    assert_send_sync::<HttpSseServer>();
    assert_send_sync::<TcpServer>();
    assert_send_sync::<UdpServer>();
    assert_send_sync::<Http2Client>();
    assert_send_sync::<SignallingService>();
    assert_send_sync::<WebSocketSignallingServer>();
    assert_send_sync::<WebRtcServer>();
    assert_send_sync::<obs::Span>();

    assert_send::<BufferBuilder>();
    assert_send::<UnitFuture>();
    assert_send::<StatusFuture>();
    assert_send::<Int64Future>();
    assert_send::<OptionalChunkFuture>();
    assert_send::<OptionalWireMessageFuture>();
    assert_send::<Http2ClientFuture>();
    assert_send::<SemaphorePermitFuture>();
}

#[test]
fn abi_info_fiber_report_and_status_payloads() {
    with_leak_check(|| {
        let info = abi_info().unwrap();
        assert_eq!(info.abi_major, 2);
        assert!(info.abi_minor >= 2);
        assert_eq!(info.pointer_size as usize, std::mem::size_of::<usize>());
        assert!(info.page_size >= 4096);
        assert!(info.has_feature(features::FOUNDATIONS));
        assert!(info.has_feature(features::RUNTIME));
        assert!(!info.version.is_empty());
        assert!(!info.target_os.is_empty());
        assert!(!info.target_arch.is_empty());

        let report = fiber_report().unwrap();
        assert!(!report.is_empty());
        assert!(!on_fiber());

        let err = Error::with_payload(
            StatusCode::PermissionDenied,
            "denied",
            "type.a11.test/detail",
            b"payload-bytes".to_vec(),
        );
        assert_eq!(err.code(), StatusCode::PermissionDenied);
        assert_eq!(err.message(), "denied");
        assert_eq!(err.to_string(), "PERMISSION_DENIED: denied");
        assert_eq!(err.payloads().len(), 1);

        let prom = UnitPromise::new().unwrap();
        let fut = prom.future().unwrap();
        prom.set_error(&err).unwrap();
        let roundtrip = block_on(fut).unwrap_err();
        assert_eq!(roundtrip.code(), StatusCode::PermissionDenied);
        assert_eq!(roundtrip.message(), "denied");
        assert_eq!(roundtrip.payloads().len(), 1);
        assert_eq!(roundtrip.payloads()[0].type_url, "type.a11.test/detail");
        assert_eq!(roundtrip.payloads()[0].payload, b"payload-bytes");

        let ok_status = Status::ok();
        assert!(ok_status.is_ok());
        assert!(ok_status.clone().into_result().is_ok());
        let err_status = Status::from(roundtrip);
        assert!(!err_status.is_ok());
        assert_eq!(
            err_status.into_result().unwrap_err().code(),
            StatusCode::PermissionDenied
        );
    });
}

#[test]
fn serial_tags_and_status_chunk_match_testdata() {
    with_leak_check(|| {
        let tags_json =
            std::fs::read_to_string(repo_root().join("testdata/serial_tags.json")).unwrap();

        let media = parse_json_string_map(&tags_json, "media_types");
        assert_eq!(media["json"], serial_tags::media_types::JSON);
        assert_eq!(media["msgpack"], serial_tags::media_types::MSGPACK);
        assert_eq!(media["text"], serial_tags::media_types::TEXT);
        assert_eq!(media["bytes"], serial_tags::media_types::BYTES);
        assert_eq!(media.len(), 4);

        let core_tags = parse_json_string_map(&tags_json, "core");
        assert_eq!(
            core_tags["chunk_metadata"],
            serial_tags::core::CHUNK_METADATA
        );
        assert_eq!(core_tags["chunk"], serial_tags::core::CHUNK);
        assert_eq!(core_tags["node_ref"], serial_tags::core::NODE_REF);
        assert_eq!(core_tags["node_fragment"], serial_tags::core::NODE_FRAGMENT);
        assert_eq!(core_tags["port"], serial_tags::core::PORT);
        assert_eq!(
            core_tags["action_message"],
            serial_tags::core::ACTION_MESSAGE
        );
        assert_eq!(core_tags["wire_message"], serial_tags::core::WIRE_MESSAGE);
        assert_eq!(core_tags["status"], serial_tags::core::STATUS);
        assert_eq!(core_tags["time"], serial_tags::core::TIME);
        assert_eq!(core_tags["duration"], serial_tags::core::DURATION);
        assert_eq!(core_tags.len(), 10);

        let sdk_tags = parse_json_string_map(&tags_json, "sdk");
        assert_eq!(sdk_tags["interaction"], serial_tags::sdk::INTERACTION);
        assert_eq!(sdk_tags["peer"], serial_tags::sdk::PEER);
        assert_eq!(sdk_tags["action_config"], serial_tags::sdk::ACTION_CONFIG);
        assert_eq!(sdk_tags["usage_metadata"], serial_tags::sdk::USAGE_METADATA);
        assert_eq!(
            sdk_tags["interact_with_antigravity_config"],
            serial_tags::sdk::INTERACT_WITH_ANTIGRAVITY_CONFIG
        );
        assert_eq!(
            sdk_tags["interact_with_claude_config"],
            serial_tags::sdk::INTERACT_WITH_CLAUDE_CONFIG
        );
        assert_eq!(
            sdk_tags["interact_with_claude_code_config"],
            serial_tags::sdk::INTERACT_WITH_CLAUDE_CODE_CONFIG
        );
        assert_eq!(
            sdk_tags["interact_with_gemini_config"],
            serial_tags::sdk::INTERACT_WITH_GEMINI_CONFIG
        );
        assert_eq!(
            sdk_tags["interact_with_gpt_config"],
            serial_tags::sdk::INTERACT_WITH_GPT_CONFIG
        );
        assert_eq!(
            sdk_tags["interact_with_codex_config"],
            serial_tags::sdk::INTERACT_WITH_CODEX_CONFIG
        );
        assert_eq!(
            sdk_tags["interact_with_ollama_config"],
            serial_tags::sdk::INTERACT_WITH_OLLAMA_CONFIG
        );
        assert_eq!(
            sdk_tags["interact_with_openrouter_config"],
            serial_tags::sdk::INTERACT_WITH_OPENROUTER_CONFIG
        );
        assert_eq!(
            sdk_tags["interact_with_vllm_config"],
            serial_tags::sdk::INTERACT_WITH_VLLM_CONFIG
        );
        assert_eq!(
            sdk_tags["interact_with_gemma_config"],
            serial_tags::sdk::INTERACT_WITH_GEMMA_CONFIG
        );
        assert_eq!(sdk_tags.len(), 14);

        let audio_tags = parse_json_string_map(&tags_json, "audio");
        assert_eq!(audio_tags["audio_buffer"], serial_tags::audio::AUDIO_BUFFER);
        assert_eq!(
            audio_tags["audio_input_options"],
            serial_tags::audio::AUDIO_INPUT_OPTIONS
        );
        assert_eq!(
            audio_tags["speech_recognizer_options"],
            serial_tags::audio::SPEECH_RECOGNIZER_OPTIONS
        );
        assert_eq!(
            audio_tags["audio_device_info"],
            serial_tags::audio::AUDIO_DEVICE_INFO
        );
        assert_eq!(
            audio_tags["audio_control_event"],
            serial_tags::audio::AUDIO_CONTROL_EVENT
        );
        assert_eq!(
            audio_tags["audio_capture_event"],
            serial_tags::audio::AUDIO_CAPTURE_EVENT
        );
        assert_eq!(
            audio_tags["transcription_event"],
            serial_tags::audio::TRANSCRIPTION_EVENT
        );
        assert_eq!(audio_tags.len(), 7);

        let sc_json =
            std::fs::read_to_string(repo_root().join("testdata/status_chunk.json")).unwrap();
        assert!(sc_json.contains(serial_tags::status_chunk::MIMETYPE));
        assert!(sc_json.contains(serial_tags::status_chunk::CLOSE_ATTRIBUTE));

        let ok_chunk = status_to_chunk(&Status::ok()).unwrap();
        assert!(ok_chunk.is_status());
        assert_eq!(ok_chunk.mimetype(), serial_tags::status_chunk::MIMETYPE);
        assert_eq!(ok_chunk.data(), decode_base64("AKCQ").as_slice());
        assert!(chunk_to_status(&ok_chunk).unwrap().is_ok());

        let failure_bytes = decode_base64("D6Rib29tkYGmcmVhc29upGRpc2s=");
        let failure_chunk =
            Chunk::new(&failure_bytes, serial_tags::status_chunk::MIMETYPE).unwrap();
        assert!(failure_chunk.is_status());
        let decoded = chunk_to_status(&failure_chunk).unwrap();
        assert_eq!(decoded.code(), StatusCode::DataLoss);
        assert_eq!(decoded.message(), "boom");

        let reencoded = status_to_chunk(&decoded).unwrap();
        assert_eq!(reencoded.data(), failure_bytes.as_slice());
    });
}

#[test]
fn buffer_builder_and_chunk_wire_message_codecs() {
    with_leak_check(|| {
        let mut builder = BufferBuilder::new(4096).unwrap();
        builder.append(b"hello ").unwrap();
        {
            let span = builder.reserve(5, 16).unwrap();
            assert!(span.len() >= 5);
            span[..5].write_copy_of_slice(b"world");
        }
        builder.advance(5).unwrap();
        let extra = Buffer::from_bytes(b"!!!").unwrap();
        builder.append_buffer(extra).unwrap();
        let buf = builder.commit().unwrap();

        assert_eq!(buf.len(), 14);
        assert!(!buf.is_empty());
        assert!(buf.segment_count() >= 1);
        let joined: Vec<u8> = buf.segments().flatten().copied().collect();
        assert_eq!(joined, b"hello world!!!");
        assert_eq!(buf.to_vec(), b"hello world!!!");

        let sub = buf.slice(6, 5).unwrap();
        assert_eq!(sub.to_vec(), b"world");
        let detached = buf.detached_slice(0, 5).unwrap();
        assert_eq!(detached.to_vec(), b"hello");
        assert_eq!(detached.clone(), detached);

        let chunk = Chunk::with_attributes(
            b"payload",
            serial_tags::media_types::BYTES,
            &[("k1", b"v1"), ("k2", b"v2")],
        )
        .unwrap();
        assert_eq!(chunk.data(), b"payload");
        assert_eq!(chunk.mimetype(), serial_tags::media_types::BYTES);
        assert_eq!(chunk.attribute_count(), 2);
        let attrs: BTreeMap<_, _> = chunk.attributes().into_iter().collect();
        assert_eq!(attrs["k1"], b"v1");
        assert_eq!(attrs["k2"], b"v2");

        let encoded = chunk.to_msgpack().unwrap();
        let decoded = Chunk::from_msgpack(&encoded.to_vec()).unwrap();
        assert_eq!(decoded.data(), b"payload");
        assert_eq!(decoded.mimetype(), serial_tags::media_types::BYTES);
        assert_eq!(decoded.attribute_count(), 2);

        let mut msg = WireMessage::new().unwrap();
        msg.set_header("trace", b"abc").unwrap();
        assert_eq!(msg.header_count(), 1);
        assert_eq!(msg.fragment_count(), 0);
        assert_eq!(msg.action_count(), 0);
        let wire_bytes = msg.to_msgpack().unwrap();
        let msg2 = WireMessage::from_msgpack(&wire_bytes.to_vec()).unwrap();
        assert_eq!(msg2.header_count(), 1);
    });
}

#[test]
fn direct_future_fast_path_waker_migration_cancel_and_drop() {
    with_leak_check(|| {
        // 1) Ready fast path: resolves on first poll without registering waker.
        let prom = UnitPromise::new().unwrap();
        let mut fut = prom.future().unwrap();
        assert!(fut.is_valid());
        assert!(!fut.is_ready());
        prom.set_ok().unwrap();
        assert!(fut.is_ready());
        let sig = ThreadSignal::new();
        let waker = Waker::from(Arc::clone(&sig));
        let mut cx = Context::from_waker(&waker);
        assert!(matches!(
            Pin::new(&mut fut).poll(&mut cx),
            Poll::Ready(Ok(()))
        ));
        drop(fut);
        drop(prom);

        // 2) Pending path + spurious poll + waker migration across tasks.
        let prom = Arc::new(UnitPromise::new().unwrap());
        let mut fut = prom.future().unwrap();
        let sig_a = ThreadSignal::new();
        let sig_b = ThreadSignal::new();
        let waker_a = Waker::from(Arc::clone(&sig_a));
        let waker_b = Waker::from(Arc::clone(&sig_b));
        let mut cx_a = Context::from_waker(&waker_a);
        let mut cx_b = Context::from_waker(&waker_b);
        assert!(Pin::new(&mut fut).poll(&mut cx_a).is_pending());
        // Migrate to waker_b via second poll.
        assert!(Pin::new(&mut fut).poll(&mut cx_b).is_pending());

        let prom_bg = Arc::clone(&prom);
        let setter = thread::spawn(move || {
            thread::sleep(Duration::from_millis(10));
            prom_bg.set_ok().unwrap();
        });
        sig_b.wait();
        assert!(matches!(
            Pin::new(&mut fut).poll(&mut cx_b),
            Poll::Ready(Ok(()))
        ));
        setter.join().unwrap();
        drop(fut);
        drop(prom);

        // 3) Drop pending future before promise settles (must not leak or crash).
        let prom = UnitPromise::new().unwrap();
        let mut fut = prom.future().unwrap();
        let waker = Waker::from(ThreadSignal::new());
        let mut cx = Context::from_waker(&waker);
        assert!(Pin::new(&mut fut).poll(&mut cx).is_pending());
        drop(fut);
        prom.set_ok().unwrap();
        drop(prom);

        // 4) Cancelable sleep via linked CancellationSource and via Future::cancel().
        let parent_cs = CancellationSource::new().unwrap();
        let child_cs = CancellationSource::linked(&parent_cs).unwrap();
        let sleep_fut = sleep_for(Duration::from_secs(10), Some(&child_cs)).unwrap();
        parent_cs.request_cancel(StatusCode::Cancelled, "parent stop");
        assert!(child_cs.is_cancelled());
        let err = block_on(sleep_fut).unwrap_err();
        assert_eq!(err.code(), StatusCode::Cancelled);

        let sleep_fut2 = sleep_for(Duration::from_secs(10), None).unwrap();
        sleep_fut2.cancel().unwrap();
        let err2 = block_on(sleep_fut2).unwrap_err();
        assert_eq!(err2.code(), StatusCode::Cancelled);

        // Short natural sleep completes with Ok(()).
        let short_sleep = sleep_for(Duration::from_millis(5), None).unwrap();
        block_on(short_sleep).unwrap();
    });
}

#[test]
fn blocking_pool_fiber_tasks_and_strand_fifo() {
    with_leak_check(|| {
        let pool = BlockingPool::new(2, 16).unwrap();
        assert_eq!(pool.concurrency(), 2);
        assert!(!pool.is_worker());

        let post_hits = Arc::new(AtomicUsize::new(0));
        let post_hits_bg = Arc::clone(&post_hits);
        pool.try_post(move || {
            post_hits_bg.fetch_add(1, Ordering::SeqCst);
        })
        .unwrap();
        pool.wait_idle();
        assert_eq!(post_hits.load(Ordering::SeqCst), 1);

        let saw_worker = Arc::new(AtomicBool::new(false));
        let saw_worker_bg = Arc::clone(&saw_worker);
        pool.execute(|| {
            saw_worker_bg.store(pool.is_worker(), Ordering::SeqCst);
            Ok(())
        })
        .unwrap();
        assert!(saw_worker.load(Ordering::SeqCst));

        // Cooperative fiber pool task sees on_fiber() == true.
        let saw_fiber = Arc::new(AtomicBool::new(false));
        let saw_fiber_bg = Arc::clone(&saw_fiber);
        let fut = submit_task(move || {
            saw_fiber_bg.store(on_fiber(), Ordering::SeqCst);
            Ok(())
        })
        .unwrap();
        block_on(fut).unwrap();
        assert!(saw_fiber.load(Ordering::SeqCst));

        // Fire-and-forget schedule().
        let sched_done = ThreadSignal::new();
        let sched_done_bg = Arc::clone(&sched_done);
        schedule(move || {
            sched_done_bg.wake_by_ref();
        })
        .unwrap();
        sched_done.wait();

        // Strand preserves strict FIFO order.
        let strand = Strand::new(16).unwrap();
        assert!(!strand.is_closed());
        let order = Arc::new(Mutex::new(Vec::new()));
        let mut last_fut = None;
        for i in 0..16usize {
            let log = Arc::clone(&order);
            last_fut = Some(
                strand
                    .post_task(move || {
                        log.lock().unwrap().push(i);
                        Ok(())
                    })
                    .unwrap(),
            );
        }
        block_on(last_fut.unwrap()).unwrap();
        block_on(strand.drain_async().unwrap()).unwrap();
        assert_eq!(*order.lock().unwrap(), (0..16).collect::<Vec<_>>());
        strand.close(Some(&Error::new(StatusCode::Aborted, "closing")));
        assert!(strand.is_closed());
    });
}

#[test]
fn sqlite_persistence_and_reopen() {
    with_leak_check(|| {
        let db_path = temp_path("a11_rust_sqlite");
        let db_str = db_path.to_str().unwrap();

        {
            let factory = SqliteChunkStoreFactory::new(db_str).unwrap();
            let nodes = NodeMap::with_sqlite_factory(&factory).unwrap();
            let node = nodes.get("persisted-stream").unwrap();
            assert!(nodes.contains("persisted-stream"));
            assert_eq!(nodes.len(), 1);
            assert!(nodes.get_if_exists("missing").unwrap().is_none());

            block_on(async {
                node.put_bytes(b"alpha", serial_tags::media_types::TEXT, false)
                    .unwrap()
                    .await
                    .unwrap();
                node.put_bytes(b"beta", serial_tags::media_types::TEXT, false)
                    .unwrap()
                    .await
                    .unwrap();
                node.finalize(true, true).unwrap().await.unwrap();
            });
        }

        {
            let factory = SqliteChunkStoreFactory::new(db_str).unwrap();
            let nodes = NodeMap::with_sqlite_factory(&factory).unwrap();
            let node = nodes.get("persisted-stream").unwrap();
            let collected = block_on(async {
                let mut out = Vec::new();
                while let Some(chunk) = node.next_chunk(None).unwrap().await.unwrap() {
                    out.push(chunk.data().to_vec());
                }
                out
            });
            assert_eq!(collected, vec![b"alpha".to_vec(), b"beta".to_vec()]);
        }

        let _ = std::fs::remove_file(&db_path);
        let _ = std::fs::remove_file(format!("{db_str}-wal"));
        let _ = std::fs::remove_file(format!("{db_str}-shm"));
    });
}

#[test]
fn batched_put_and_take_micro_benchmark() {
    with_leak_check(|| {
        const BATCH: usize = 64;
        const ROUNDS: usize = 256;
        let payload = b"0123456789abcdef";

        let nodes = NodeMap::new().unwrap();
        let node = nodes.get("bench").unwrap();
        let items: Vec<PutBytesItem<'_>> = (0..BATCH)
            .map(|_| PutBytesItem {
                data: payload,
                mimetype: serial_tags::media_types::BYTES,
                final_chunk: false,
            })
            .collect();

        // Warm up once before timing.
        let warm = node.put_bytes_batch(&items).unwrap();
        assert_eq!(warm.submitted, BATCH);
        if let Some(pending) = warm.pending {
            block_on(pending).unwrap();
        }
        let mut scratch = Vec::with_capacity(BATCH);
        let warm_taken = node.try_take_into(&mut scratch, BATCH).unwrap();
        assert_eq!(warm_taken, BATCH);
        scratch.clear();

        // Benchmark zero-reallocation try_take_into loop.
        let start = Instant::now();
        let mut total_chunks = 0usize;
        for _ in 0..ROUNDS {
            let res = node.put_bytes_batch(&items).unwrap();
            assert_eq!(res.submitted, BATCH);
            if let Some(pending) = res.pending {
                block_on(pending).unwrap();
            }
            scratch.clear();
            let count = node.try_take_into(&mut scratch, BATCH).unwrap();
            assert_eq!(count, BATCH);
            assert_eq!(scratch[0].data(), payload);
            total_chunks += count;
        }
        let elapsed = start.elapsed();
        let us = elapsed.as_secs_f64() * 1e6;
        let ns_per_chunk = elapsed.as_nanos() as f64 / total_chunks as f64;
        println!(
            "Rust batch put+try_take_into ({total_chunks} chunks in {ROUNDS}x{BATCH}): {us:.2} us ({ns_per_chunk:.1} ns/chunk)"
        );

        // Also exercise try_take_chunks returning TakeChunksResult.
        let res = node.put_bytes_batch(&items).unwrap();
        assert_eq!(res.submitted, BATCH);
        if let Some(pending) = res.pending {
            block_on(pending).unwrap();
        }
        let taken = node
            .try_take_chunks(BATCH, Some(Duration::ZERO), false)
            .unwrap();
        assert_eq!(taken.chunks.len(), BATCH);
        assert!(!taken.eof);
    });
}

#[test]
fn streaming_echo_in_process_and_compressing_and_session_with_recv() {
    with_leak_check(|| {
        let exec = TestExecutor::new(2);
        let registry = ActionRegistry::new().unwrap();
        register_async_echo(&registry, exec.spawner());
        assert!(registry.is_registered("echo"));

        let service = Service::new(&registry, None, true).unwrap();
        assert!(!service.describe("echo", "").unwrap().is_empty());

        // Plain in-process WireStream pair.
        let (srv_stream, cli_stream) = WireStream::in_process_pair().unwrap();
        assert!(!srv_stream.id().unwrap().is_empty());
        let serve_fut = service.serve(&srv_stream, true).unwrap();
        let received = block_on(run_echo_client(&registry, &cli_stream, &["one", "two"]));
        assert_eq!(received, vec!["one", "two"]);
        block_on(serve_fut).unwrap();

        // Compressing WireStream pair over in-process streams.
        let (raw_s, raw_c) = WireStream::in_process_pair().unwrap();
        let comp_s = WireStream::compressing(&raw_s, CompressionAlgorithm::Auto, false).unwrap();
        let comp_c = WireStream::compressing(&raw_c, CompressionAlgorithm::Auto, false).unwrap();
        let serve_fut2 = service.serve(&comp_s, true).unwrap();
        let received2 = block_on(run_echo_client(&registry, &comp_c, &["compressed-payload"]));
        assert_eq!(received2, vec!["compressed-payload"]);
        block_on(serve_fut2).unwrap();

        // Raw SessionWithRecv receiving an action dispatch WireMessage + EOF.
        let (s1, s2) = WireStream::in_process_pair().unwrap();
        let client_nodes = NodeMap::new().unwrap();
        let sess_a = Session::new(Some(&client_nodes), None, &[]).unwrap();
        let sess_b = SessionWithRecv::new(None, None).unwrap();
        block_on(async {
            sess_a.add_stream(&s1, false).unwrap().await.unwrap();
            sess_b.add_stream(&s2, true).unwrap().await.unwrap();

            let call = registry
                .make_action("echo", "", Some(&client_nodes), Some(&s1), Some(&sess_a))
                .unwrap();
            call.call().unwrap().await.unwrap();

            let got = sess_b.recv().unwrap().await.unwrap().expect("message");
            assert_eq!(got.action_count(), 1);

            let _ = call.cancel();
            drop(call);
            let done_err = Error::new(StatusCode::Cancelled, "session_with_recv test finished");
            sess_a.abort(&done_err).unwrap();
            let _ = sess_b.recv().unwrap().await;
            sess_b.half_close().unwrap();
            let _ = sess_a.done().unwrap().await;
            let _ = sess_b.done().unwrap().await;
        });
    });
}

#[test]
fn streaming_echo_over_websocket_http_sse_and_webrtc() {
    with_leak_check(|| {
        let info = abi_info().unwrap();
        let exec = TestExecutor::new(2);

        // 1) WebSocket (async Rust handler).
        if info.has_feature(features::HTTP) {
            let registry = ActionRegistry::new().unwrap();
            register_async_echo(&registry, exec.spawner());
            let service = Service::new(&registry, None, true).unwrap();
            let ws_srv = WebSocketServer::start(&service, "127.0.0.1", 0, None, None).unwrap();
            let url = format!("ws://127.0.0.1:{}/a11", ws_srv.port());
            let ws_cli = WireStream::connect_websocket(&url, None, false).unwrap();

            let out = block_on(run_echo_client(
                &registry,
                &ws_cli,
                &["ws-alpha", "ws-beta"],
            ));
            assert_eq!(out, vec!["ws-alpha", "ws-beta"]);
            drop(ws_cli);
            ws_srv.stop().unwrap();
        }

        // 2) HTTP/SSE (sync fiber-pooled Rust handler).
        if info.has_feature(features::HTTP) {
            let registry = ActionRegistry::new().unwrap();
            register_sync_echo(&registry);
            let service = Service::new(&registry, None, true).unwrap();
            let sse_srv = HttpSseServer::start(&service, "127.0.0.1", 0, None, None).unwrap();
            let url = format!("http://127.0.0.1:{}/", sse_srv.port());
            let sse_cli = WireStream::connect_http_sse(&url, None, false, false).unwrap();

            let out = block_on(run_echo_client(&registry, &sse_cli, &["sse-hello"]));
            assert_eq!(out, vec!["sse-hello"]);
            drop(sse_cli);
            sse_srv.stop().unwrap();
        }

        // 3) WebRTC over in-process signalling.
        if info.has_feature(features::WEBRTC) {
            let registry = ActionRegistry::new().unwrap();
            register_async_echo(&registry, exec.spawner());
            let service = Service::new(&registry, None, true).unwrap();
            let signalling = SignallingService::new().unwrap();
            let rtc_srv = WebRtcServer::start("rust-server", &signalling, &service).unwrap();
            let rtc_cli =
                WireStream::connect_webrtc("rust-client", "rust-server", &signalling).unwrap();

            let out = block_on(run_echo_client(&registry, &rtc_cli, &["webrtc-msg"]));
            assert_eq!(out, vec!["webrtc-msg"]);
            drop(rtc_cli);
            rtc_srv.stop().unwrap();
        }
    });
}

#[test]
fn handler_panic_containment_sync_and_async() {
    with_leak_check(|| {
        let exec = TestExecutor::new(2);
        let registry = ActionRegistry::new().unwrap();

        let mut sync_schema = ActionSchema::new("panic_sync", "panics on fiber").unwrap();
        sync_schema.add_output("out", "text", false, false).unwrap();
        registry
            .register(&sync_schema, |_action: Action| -> Result<(), Error> {
                panic!("boom sync");
            })
            .unwrap();

        let mut inline_schema = ActionSchema::new("panic_inline", "panics inline").unwrap();
        inline_schema
            .add_output("out", "text", false, false)
            .unwrap();
        registry
            .register_inline(&inline_schema, |_action: Action| -> Result<(), Error> {
                panic!("boom inline");
            })
            .unwrap();

        let mut async_schema = ActionSchema::new("panic_async", "panics in future").unwrap();
        async_schema
            .add_output("out", "text", false, false)
            .unwrap();
        registry
            .register_async(
                &async_schema,
                exec.spawner(),
                |_action: Action| async move {
                    sleep_for(Duration::from_millis(2), None)?.await?;
                    panic!("boom async");
                },
            )
            .unwrap();

        let node_map = NodeMap::new().unwrap();
        for (name, needle) in [
            ("panic_sync", "boom sync"),
            ("panic_inline", "boom inline"),
            ("panic_async", "boom async"),
        ] {
            let action = registry
                .make_action(name, "", Some(&node_map), None, None)
                .unwrap();
            action.run().unwrap();
            let err = block_on(action.wait().unwrap()).unwrap_err();
            assert_eq!(err.code(), StatusCode::Internal);
            assert!(
                err.message().contains(needle),
                "expected {needle:?} in {:?}",
                err.message()
            );
            block_on(action.wait_for_cleanup().unwrap()).unwrap();
        }
    });
}

#[test]
fn flow_service_and_interpreter_and_sdks() {
    with_leak_check(|| {
        let resp = flow::service_handle(r#"{"method":"check","source":"flow {}\n"}"#).unwrap();
        assert!(!resp.is_empty());
        assert!(resp.contains("diagnostics"));

        let exit_code = block_on(
            flow::run("flow {}\n", "test.flow", None, "", false, None, None, None).unwrap(),
        )
        .unwrap();
        assert_eq!(exit_code, 0);

        let info = abi_info().unwrap();
        let registry = ActionRegistry::new().unwrap();
        let tmp_dir = temp_path("a11_rust_sdk_root");
        std::fs::create_dir_all(&tmp_dir).unwrap();
        let tmp_str = tmp_dir.to_str().unwrap();

        if info.has_feature(features::FLOW_ACTIONS) {
            flow::register_flow_actions(&registry, tmp_str, false).unwrap();
        }
        if info.has_feature(features::SEARCH_ACTIONS) {
            search::register_search_actions(&registry, tmp_str).unwrap();
        }
        if info.has_feature(features::AUDIO) {
            audio::register_audio_actions(&registry).unwrap();
            let _devices = audio::list_input_devices();
        }
        if info.has_feature(features::HTTP) {
            registry.register_http_actions().unwrap();
        }

        obs::configure("rust-test", obs::ObsExporter::InMemory, "", &[], true).unwrap();
        assert!(obs::is_configured());
        obs::clear_recorded_spans();
        {
            let root = obs::Span::start_root("rust-root", obs::SpanKind::Server, "").unwrap();
            assert!(root.is_recording());
            let trace_id = root.trace_id().unwrap();
            let root_span_id = root.span_id().unwrap();
            assert_eq!(trace_id.len(), 32);
            assert_eq!(root_span_id.len(), 16);
            root.set_string_attribute("a11.lang", "rust");
            root.set_int_attribute("a11.items", 42);
            root.add_event("started");

            let child =
                obs::Span::start_child("rust-child", obs::SpanKind::Internal, &root).unwrap();
            assert!(child.is_recording());
            assert_eq!(child.trace_id().unwrap(), trace_id);
            assert_ne!(child.span_id().unwrap(), root_span_id);
            child.set_status(&Status::ok());
            child.end();

            root.set_status(&Status::ok());
            root.end();
        }
        assert!(obs::recorded_span_count() >= 2);
        obs::shutdown();

        let _ = std::fs::remove_dir_all(&tmp_dir);
    });
}

#[test]
fn task_group_semaphore_and_notification() {
    with_leak_check(|| {
        // 1) TaskGroup: spawn, track, seal, drain, and FailFast + cancel_all.
        let group = TaskGroup::new(TaskGroupPolicy::RunToCompletion).unwrap();
        let ran = Arc::new(AtomicUsize::new(0));
        let ran_bg = Arc::clone(&ran);
        let spawned = group
            .spawn(move || {
                ran_bg.fetch_add(1, Ordering::SeqCst);
                Ok(())
            })
            .unwrap();
        let prom = UnitPromise::new().unwrap();
        let tracked = prom.future().unwrap();
        group.track(&tracked).unwrap();
        assert!(group.active_count() >= 1);
        group.seal();
        let after_seal = group.spawn(|| Ok(()));
        assert!(after_seal.is_err());

        prom.set_ok().unwrap();
        block_on(spawned).unwrap();
        block_on(tracked).unwrap();
        block_on(group.drain().unwrap()).unwrap();
        assert_eq!(ran.load(Ordering::SeqCst), 1);
        assert_eq!(group.active_count(), 0);
        drop(prom);
        drop(group);

        let fast_group = TaskGroup::new(TaskGroupPolicy::FailFast).unwrap();
        let sleepy = sleep_for(Duration::from_secs(10), None).unwrap();
        fast_group.track(&sleepy).unwrap();
        fast_group.cancel_all();
        let err = block_on(sleepy).unwrap_err();
        assert_eq!(err.code(), StatusCode::Cancelled);
        let _ = block_on(fast_group.drain().unwrap());
        drop(fast_group);

        // 2) Semaphore: try_acquire, direct Future<Output = Result<SemaphorePermit, Error>>,
        //    release, and cancellation.
        let sem = Arc::new(Semaphore::new(3).unwrap());
        assert_eq!(sem.capacity(), 3);
        assert_eq!(sem.available(), 3);

        let p1 = sem.try_acquire(2).expect("2 permits available");
        assert!(p1.held());
        assert_eq!(p1.count(), 2);
        assert_eq!(sem.available(), 1);
        assert!(sem.try_acquire(2).is_none());

        let pending_fut = sem.acquire(2).unwrap();
        assert!(pending_fut.is_valid());
        assert!(!pending_fut.is_ready());

        let releaser = thread::spawn(move || {
            thread::sleep(Duration::from_millis(10));
            p1.release();
            assert!(!p1.held());
            assert_eq!(p1.count(), 0);
        });
        let p2 = block_on(pending_fut).unwrap();
        releaser.join().unwrap();
        assert!(p2.held());
        assert_eq!(p2.count(), 2);
        assert_eq!(sem.available(), 1);

        // Cancel a queued acquire while permits are held.
        let cancel_fut = sem.acquire(2).unwrap();
        cancel_fut.cancel().unwrap();
        let cancel_err = block_on(cancel_fut).unwrap_err();
        assert_eq!(cancel_err.code(), StatusCode::Cancelled);

        drop(p2);
        assert_eq!(sem.available(), 3);

        // Ready fast path on acquire().
        let fast_permit = block_on(sem.acquire(1).unwrap()).unwrap();
        assert_eq!(fast_permit.count(), 1);
        drop(fast_permit);
        assert_eq!(sem.available(), 3);
        drop(sem);

        // 3) Notification: pending wait, notify, ready wait, and cancelable wait.
        let notif = Arc::new(Notification::new().unwrap());
        assert!(!notif.has_been_notified());
        let wait_fut = notif.wait(Some(Duration::from_secs(5)), None).unwrap();
        let notif_bg = Arc::clone(&notif);
        let notifier = thread::spawn(move || {
            thread::sleep(Duration::from_millis(10));
            assert!(notif_bg.notify());
            assert!(!notif_bg.notify());
        });
        block_on(wait_fut).unwrap();
        notifier.join().unwrap();
        assert!(notif.has_been_notified());
        // Already notified fast path.
        block_on(notif.wait(Some(Duration::from_secs(1)), None).unwrap()).unwrap();

        let notif2 = Notification::new().unwrap();
        let cs = CancellationSource::new().unwrap();
        let wait_cancel = notif2
            .wait(Some(Duration::from_secs(10)), Some(&cs))
            .unwrap();
        cs.request_cancel(StatusCode::Cancelled, "stop waiting");
        let wait_err = block_on(wait_cancel).unwrap_err();
        assert_eq!(wait_err.code(), StatusCode::Cancelled);
    });
}

#[test]
fn streaming_echo_over_tcp_and_udp() {
    with_leak_check(|| {
        let info = abi_info().unwrap();
        if !info.has_feature(features::HTTP) {
            return;
        }
        let exec = TestExecutor::new(2);

        // 1) TCP server + client echo (compact_envelopes = false).
        {
            let registry = ActionRegistry::new().unwrap();
            register_async_echo(&registry, exec.spawner());
            let service = Service::new(&registry, None, true).unwrap();
            let tcp_srv = TcpServer::bind(&service, "127.0.0.1", 0, false).unwrap();
            assert!(tcp_srv.port() > 0);
            let tcp_cli = WireStream::connect_tcp("127.0.0.1", tcp_srv.port(), false).unwrap();

            let out = block_on(run_echo_client(
                &registry,
                &tcp_cli,
                &["tcp-one", "tcp-two"],
            ));
            assert_eq!(out, vec!["tcp-one", "tcp-two"]);
            drop(tcp_cli);
            tcp_srv.stop().unwrap();
        }

        // 2) Reliable UDP server + client echo.
        {
            let registry = ActionRegistry::new().unwrap();
            register_async_echo(&registry, exec.spawner());
            let service = Service::new(&registry, None, true).unwrap();
            let udp_srv = UdpServer::bind(&service, "127.0.0.1", 0, true, false).unwrap();
            assert!(udp_srv.port() > 0);
            let udp_cli =
                WireStream::connect_udp("127.0.0.1", udp_srv.port(), true, false).unwrap();

            let out = block_on(run_echo_client(
                &registry,
                &udp_cli,
                &["udp-alpha", "udp-beta"],
            ));
            assert_eq!(out, vec!["udp-alpha", "udp-beta"]);
            drop(udp_cli);
            udp_srv.stop().unwrap();
        }
    });
}

#[test]
fn future_try_get_non_consuming() {
    with_leak_check(|| {
        // 1) UnitFuture::try_get(&self): pending -> Ok repeated -> Err repeated.
        let prom_ok = UnitPromise::new().unwrap();
        let fut_ok = prom_ok.future().unwrap();
        assert!(fut_ok.try_get().is_none());
        prom_ok.set_ok().unwrap();
        assert_eq!(fut_ok.try_get(), Some(Ok(())));
        assert_eq!(fut_ok.try_get(), Some(Ok(())));

        let prom_err = UnitPromise::new().unwrap();
        let fut_err = prom_err.future().unwrap();
        assert!(fut_err.try_get().is_none());
        let expected = Error::new(StatusCode::Unavailable, "try-get-fail");
        prom_err.set_error(&expected).unwrap();
        assert_eq!(fut_err.try_get(), Some(Err(expected.clone())));
        assert_eq!(fut_err.try_get(), Some(Err(expected)));

        // 2) StatusFuture::try_get(&self): ready Err on uncalled action, and
        //    pending -> ready Ok(Status::ok()) on a dispatched remote action.
        let registry = ActionRegistry::new().unwrap();
        let mut schema = ActionSchema::new("noop", "instant ok").unwrap();
        schema.add_output("out", "text", false, false).unwrap();
        registry
            .register_inline(&schema, |_action: Action| Ok(()))
            .unwrap();
        let nodes = NodeMap::new().unwrap();
        let uncalled = registry
            .make_action("noop", "", Some(&nodes), None, None)
            .unwrap();
        let err_disp = uncalled.wait_for_dispatch().unwrap();
        assert!(matches!(err_disp.try_get(), Some(Err(_))));
        assert!(matches!(err_disp.try_get(), Some(Err(_))));
        drop(err_disp);
        drop(uncalled);

        let service = Service::new(&registry, None, true).unwrap();
        let (srv_stream, cli_stream) = WireStream::in_process_pair().unwrap();
        let serve_fut = service.serve(&srv_stream, true).unwrap();
        let sess = Session::new(Some(&nodes), None, &[]).unwrap();
        block_on(sess.add_stream(&cli_stream, false).unwrap()).unwrap();
        let remote = registry
            .make_action("noop", "", Some(&nodes), Some(&cli_stream), Some(&sess))
            .unwrap();
        block_on(remote.call().unwrap()).unwrap();
        let disp_fut = remote.wait_for_dispatch().unwrap();
        let deadline = Instant::now() + Duration::from_secs(5);
        loop {
            if let Some(res) = disp_fut.try_get() {
                assert!(res.expect("outer ok").is_ok());
                break;
            }
            assert!(Instant::now() < deadline, "dispatch future timed out");
            thread::sleep(Duration::from_millis(1));
        }
        assert!(disp_fut.try_get().unwrap().unwrap().is_ok());
        block_on(remote.wait().unwrap()).unwrap();
        block_on(remote.wait_for_cleanup().unwrap()).unwrap();
        drop(disp_fut);
        drop(remote);
        sess.half_close().unwrap();
        block_on(sess.done().unwrap()).unwrap();
        block_on(serve_fut).unwrap();

        // 3) Int64Future::try_get(&self) via Flow interpreter run.
        let int_fut = flow::run(
            "flow {}\n",
            "try_get.flow",
            None,
            "",
            false,
            None,
            None,
            None,
        )
        .unwrap();
        let deadline = Instant::now() + Duration::from_secs(5);
        loop {
            if let Some(res) = int_fut.try_get() {
                assert_eq!(res.unwrap(), 0);
                break;
            }
            assert!(Instant::now() < deadline, "flow future timed out");
            thread::sleep(Duration::from_millis(1));
        }
        assert_eq!(int_fut.try_get(), Some(Ok(0)));
        assert_eq!(int_fut.try_get(), Some(Ok(0)));
    });
}

#[test]
fn wire_stream_callbacks_send_and_drain() {
    with_leak_check(|| {
        let (client, server) = WireStream::in_process_pair().unwrap();

        let srv_msgs = Arc::new(AtomicUsize::new(0));
        let srv_eof = ThreadSignal::new();
        let srv_done = ThreadSignal::new();

        let srv_msgs_cb = Arc::clone(&srv_msgs);
        let srv_eof_cb = Arc::clone(&srv_eof);
        let srv_done_cb = Arc::clone(&srv_done);

        let cli_done = ThreadSignal::new();
        let cli_done_cb = Arc::clone(&cli_done);

        let accept_fut = server
            .accept(
                move |msg| {
                    match msg {
                        Some(m) => {
                            assert_eq!(m.fragment_count(), 1);
                            srv_msgs_cb.fetch_add(1, Ordering::SeqCst);
                        }
                        None => {
                            srv_eof_cb.wake_by_ref();
                        }
                    }
                    Ok(())
                },
                move || {
                    srv_done_cb.wake_by_ref();
                    Ok(())
                },
            )
            .unwrap();

        let start_fut = client
            .start_with_promises(
                |_msg, promise| {
                    let _ = promise.set_ok();
                },
                move |promise| {
                    cli_done_cb.wake_by_ref();
                    let _ = promise.set_ok();
                },
            )
            .unwrap();

        block_on(accept_fut).unwrap();
        block_on(start_fut).unwrap();

        let chunk = Chunk::new(b"wire-callback-payload", serial_tags::media_types::TEXT).unwrap();
        let mut msg = WireMessage::new().unwrap();
        msg.add_node_fragment("node-a", &chunk, 0, false).unwrap();
        assert_eq!(msg.fragment_count(), 1);

        client.send(&msg).unwrap();
        client.half_close().unwrap();
        block_on(client.drain_outgoing().unwrap()).unwrap();

        srv_eof.wait();
        assert_eq!(srv_msgs.load(Ordering::SeqCst), 1);

        server.half_close().unwrap();
        srv_done.wait();
        cli_done.wait();
    });
}

#[test]
fn tcp_server_with_handler_custom_stream() {
    with_leak_check(|| {
        let info = abi_info().unwrap();
        if !info.has_feature(features::HTTP) {
            return;
        }

        let accepted_count = Arc::new(AtomicUsize::new(0));
        let accepted_cb = Arc::clone(&accepted_count);
        let srv_rx_count = Arc::new(AtomicUsize::new(0));
        let srv_rx_cb = Arc::clone(&srv_rx_count);
        let srv_done_sig = ThreadSignal::new();
        let srv_done_cb = Arc::clone(&srv_done_sig);

        let server = TcpServer::with_handler("127.0.0.1", 0, false, move |stream| {
            accepted_cb.fetch_add(1, Ordering::SeqCst);
            let stream = Arc::new(stream);
            let stream_weak = Arc::downgrade(&stream);
            let stream_holder = Arc::new(Mutex::new(Some(Arc::clone(&stream))));
            let rx = Arc::clone(&srv_rx_cb);
            let done_sig = Arc::clone(&srv_done_cb);
            let accept_fut = stream.accept(
                move |msg| {
                    let Some(s) = stream_weak.upgrade() else {
                        return Ok(());
                    };
                    match msg {
                        Some(m) => {
                            rx.fetch_add(m.fragment_count(), Ordering::SeqCst);
                            let reply_chunk =
                                Chunk::new(b"tcp-pong", serial_tags::media_types::TEXT)?;
                            let mut reply = WireMessage::new()?;
                            reply.add_node_fragment("reply", &reply_chunk, 0, false)?;
                            s.send(&reply)?;
                        }
                        None => {
                            let _ = s.half_close();
                        }
                    }
                    Ok(())
                },
                move || {
                    let _ = stream_holder.lock().unwrap().take();
                    done_sig.wake_by_ref();
                    Ok(())
                },
            )?;
            drop(stream);
            accept_fut.await_blocking(Some(Duration::from_secs(5)))
        })
        .unwrap();

        let client = WireStream::connect_tcp("127.0.0.1", server.port(), false).unwrap();
        let cli_rx = Arc::new(AtomicUsize::new(0));
        let cli_rx_cb = Arc::clone(&cli_rx);
        let cli_got_reply = ThreadSignal::new();
        let cli_got_reply_cb = Arc::clone(&cli_got_reply);
        let cli_done = ThreadSignal::new();
        let cli_done_cb = Arc::clone(&cli_done);

        let start_fut = client
            .start(
                move |msg| {
                    if let Some(m) = msg {
                        cli_rx_cb.fetch_add(m.fragment_count(), Ordering::SeqCst);
                        cli_got_reply_cb.wake_by_ref();
                    }
                    Ok(())
                },
                move || {
                    cli_done_cb.wake_by_ref();
                    Ok(())
                },
            )
            .unwrap();
        block_on(start_fut).unwrap();

        let chunk = Chunk::new(b"tcp-ping", serial_tags::media_types::TEXT).unwrap();
        let mut msg = WireMessage::new().unwrap();
        msg.add_node_fragment("req", &chunk, 0, false).unwrap();
        client.send(&msg).unwrap();

        cli_got_reply.wait();
        assert_eq!(cli_rx.load(Ordering::SeqCst), 1);

        client.half_close().unwrap();
        block_on(client.drain_outgoing().unwrap()).unwrap();
        cli_done.wait();
        srv_done_sig.wait();

        assert_eq!(accepted_count.load(Ordering::SeqCst), 1);
        assert_eq!(srv_rx_count.load(Ordering::SeqCst), 1);
        drop(client);
        server.stop().unwrap();
    });
}

#[test]
fn service_and_session_with_callbacks_and_dispatch() {
    with_leak_check(|| {
        let exec = TestExecutor::new(2);
        let registry = ActionRegistry::new().unwrap();
        register_async_echo(&registry, exec.spawner());

        // 1) Service::with_callbacks (on_connection + on_message + on_done).
        let conn_hits = Arc::new(AtomicUsize::new(0));
        let msg_hits = Arc::new(AtomicUsize::new(0));
        let done_hits = Arc::new(AtomicUsize::new(0));

        let conn_cb = Arc::clone(&conn_hits);
        let msg_cb = Arc::clone(&msg_hits);
        let done_cb = Arc::clone(&done_hits);

        let svc_callbacks = ServiceCallbacks::new()
            .on_connection(move |session, stream| {
                assert!(!session.id()?.is_empty());
                assert!(!stream.id()?.is_empty());
                conn_cb.fetch_add(1, Ordering::SeqCst);
                Ok(())
            })
            .on_message_with_promise(move |session, stream, msg, promise| {
                msg_cb.fetch_add(1, Ordering::SeqCst);
                match msg {
                    Some(m) => match session.dispatch_wire_message(&m, Some(&stream)) {
                        Ok(fut) => fut.forward_to(promise),
                        Err(err) => {
                            let _ = promise.set_error(&err);
                        }
                    },
                    None => {
                        let _ = session.half_close();
                        let _ = promise.set_ok();
                    }
                }
            })
            .on_done(move |_session, _stream| {
                done_cb.fetch_add(1, Ordering::SeqCst);
                Ok(())
            });

        let service = Service::with_callbacks(&registry, None, true, svc_callbacks).unwrap();
        let (srv_stream, cli_stream) = WireStream::in_process_pair().unwrap();
        let serve_fut = service.serve(&srv_stream, true).unwrap();

        // 2) Client Session::with_callbacks delegating inbound messages via
        //    session.dispatch_wire_message(...) + on_done.
        let cli_msg_hits = Arc::new(AtomicUsize::new(0));
        let cli_done_hits = Arc::new(AtomicUsize::new(0));
        let cli_msg_cb = Arc::clone(&cli_msg_hits);
        let cli_done_cb = Arc::clone(&cli_done_hits);

        let cli_nodes = NodeMap::new().unwrap();
        let sess_callbacks = SessionCallbacks::new()
            .on_message_with_promise(move |session, stream, msg, promise| {
                cli_msg_cb.fetch_add(1, Ordering::SeqCst);
                match msg {
                    Some(m) => match session.dispatch_wire_message(&m, Some(&stream)) {
                        Ok(fut) => fut.forward_to(promise),
                        Err(err) => {
                            let _ = promise.set_error(&err);
                        }
                    },
                    None => {
                        let _ = promise.set_ok();
                    }
                }
            })
            .on_done(move |_session, _stream| {
                cli_done_cb.fetch_add(1, Ordering::SeqCst);
                Ok(())
            });

        let session = Session::with_callbacks(Some(&cli_nodes), None, &[], sess_callbacks).unwrap();
        block_on(async {
            session
                .add_stream(&cli_stream, false)
                .unwrap()
                .await
                .unwrap();
            let action = registry
                .make_action(
                    "echo",
                    "",
                    Some(&cli_nodes),
                    Some(&cli_stream),
                    Some(&session),
                )
                .unwrap();
            let input = action.input("in").unwrap();
            let output = action.output("out").unwrap();

            input
                .put_bytes(b"cb-echo-1", serial_tags::media_types::TEXT, false)
                .unwrap()
                .await
                .unwrap();
            input.finalize(false, true).unwrap().await.unwrap();

            action.call().unwrap().await.unwrap();
            assert!(action.wait_for_dispatch().unwrap().await.unwrap().is_ok());

            let chunk = output
                .next_chunk(Some(Duration::from_secs(5)))
                .unwrap()
                .await
                .unwrap()
                .expect("echo chunk");
            assert_eq!(chunk.data(), b"cb-echo-1");
            assert!(output
                .next_chunk(Some(Duration::from_secs(5)))
                .unwrap()
                .await
                .unwrap()
                .is_none());

            action.wait().unwrap().await.unwrap();
            action.wait_for_cleanup().unwrap().await.unwrap();
            drop(input);
            drop(output);
            drop(action);

            session.half_close().unwrap();
            session.done().unwrap().await.unwrap();
            serve_fut.await.unwrap();
        });

        assert_eq!(conn_hits.load(Ordering::SeqCst), 1);
        assert!(msg_hits.load(Ordering::SeqCst) >= 1);
        assert_eq!(done_hits.load(Ordering::SeqCst), 1);
        assert!(cli_msg_hits.load(Ordering::SeqCst) >= 1);
        assert_eq!(cli_done_hits.load(Ordering::SeqCst), 1);
    });
}
