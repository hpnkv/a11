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

#![forbid(unsafe_code)]

use std::future::Future;
use std::sync::{Arc, Condvar, Mutex};
use std::task::{Context, Poll, Wake, Waker};
use std::time::Duration;

use a11::{
    flow, serial_tags, Action, ActionRegistry, ActionSchema, Error, NodeMap, Service, Session,
    WebSocketServer, WireStream,
};

struct Signal {
    ready: Mutex<bool>,
    cv: Condvar,
}

impl Signal {
    fn new() -> Arc<Self> {
        Arc::new(Self {
            ready: Mutex::new(false),
            cv: Condvar::new(),
        })
    }

    fn wait(&self) {
        let mut guard = self.ready.lock().unwrap();
        while !*guard {
            guard = self.cv.wait(guard).unwrap();
        }
        *guard = false;
    }
}

impl Wake for Signal {
    fn wake(self: Arc<Self>) {
        self.wake_by_ref();
    }

    fn wake_by_ref(self: &Arc<Self>) {
        let mut guard = self.ready.lock().unwrap();
        *guard = true;
        self.cv.notify_one();
    }
}

fn block_on<F: Future>(future: F) -> F::Output {
    let signal = Signal::new();
    let waker = Waker::from(Arc::clone(&signal));
    let mut cx = Context::from_waker(&waker);
    let mut pinned = Box::pin(future);
    loop {
        match pinned.as_mut().poll(&mut cx) {
            Poll::Ready(value) => return value,
            Poll::Pending => signal.wait(),
        }
    }
}

fn run_websocket_echo(registry: &ActionRegistry, port: u16) -> Result<(), Error> {
    let service = Service::new(registry, None, true)?;
    let server = WebSocketServer::start(&service, "127.0.0.1", port, None, None)?;
    let url = format!("ws://127.0.0.1:{}/a11", server.port());
    let stream = WireStream::connect_websocket(&url, None, false)?;

    block_on(async {
        let node_map = NodeMap::new()?;
        let session = Session::new(Some(&node_map), None, &[])?;
        session.add_stream(&stream, false)?.await?;

        {
            let action =
                registry.make_action("echo", "", Some(&node_map), Some(&stream), Some(&session))?;
            let input = action.input("message")?;
            let output = action.output("reply")?;

            for msg in ["hello from Rust", "streaming chunk"] {
                input
                    .put_bytes(msg.as_bytes(), serial_tags::media_types::TEXT, false)?
                    .await?;
            }
            input.finalize(false, true)?.await?;

            action.call()?.await?;
            let dispatch = action.wait_for_dispatch()?.await?;
            if !dispatch.is_ok() {
                return Err(Error::new(dispatch.code(), dispatch.message()));
            }

            while let Some(chunk) = output.next_chunk(Some(Duration::from_secs(5)))?.await? {
                let text = String::from_utf8_lossy(chunk.data());
                println!("{text}");
            }

            action.wait()?.await?;
            action.wait_for_cleanup()?.await?;
        }

        session.half_close()?;
        session.done()?.await?;
        Ok::<(), Error>(())
    })?;

    server.stop()?;
    Ok(())
}

fn run(port: u16) -> Result<(), Error> {
    let registry = ActionRegistry::new()?;
    let mut schema = ActionSchema::new("echo", "Echoes text chunks back to the caller")?;
    schema.add_input("message", "str", true, false)?;
    schema.add_output("reply", "str", true, false)?;

    registry.register(&schema, |action: Action| {
        let input = action.input("message")?;
        let output = action.output("reply")?;
        while let Some(chunk) = input.next_chunk(None)?.await_blocking(None)? {
            let reply = format!("Echo: {}", String::from_utf8_lossy(chunk.data()));
            output
                .put_bytes(reply.as_bytes(), serial_tags::media_types::TEXT, false)?
                .await_blocking(None)?;
        }
        output.finalize(true, true)?.await_blocking(None)?;
        Ok(())
    })?;

    run_websocket_echo(&registry, port)?;

    let flow_source = concat!(
        "flow {\n",
        "  first = run echo(message: \"hello from Flow\")\n",
        "  string reply = take first.reply\n",
        "  run echo(message: reply)\n",
        "}\n",
    );
    let check_request = concat!(
        r#"{"method":"check","source":"flow {\n"#,
        r#"  first = run echo(message: \"hello from Flow\")\n"#,
        r#"  string reply = take first.reply\n"#,
        r#"  run echo(message: reply)\n"#,
        r#"}\n"}"#,
    );
    let check_response = flow::service_handle(check_request)?;
    println!("Flow check: {check_response}");

    let exit_code = block_on(flow::run(
        flow_source,
        "echo.flow",
        Some(&registry),
        "",
        false,
        None,
        None,
        None,
    )?)?;
    println!("Flow exit code: {exit_code}");
    Ok(())
}

fn main() -> Result<(), Box<dyn std::error::Error>> {
    let port: u16 = match std::env::args().nth(1) {
        Some(raw) => raw.parse()?,
        None => 0,
    };
    run(port)?;
    Ok(())
}
