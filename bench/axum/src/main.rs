//! The Axum server that bench.py compares cerveur with.
//!
//! It serves the endpoints bench.py measures, answering as cerveur's demo does,
//! and takes the same command line (`--bind=ADDR [port] [threads]`), so that
//!     python3 bench.py --server bench/axum/target/release/cerveur-axum-bench
//! measures it the same way. Not part of cerveur.
//!
//!   GET  /              "Hello from STC coroutines!\n" (27 bytes, as cerveur's demo)
//!   GET  /stream?n=N    N lines "line i\n", built in one buffer, sent chunked
//!   GET  /stream-items?n=N   the same, one chunk per line (a stream of items)
//!   POST /echo          the request body streamed back, chunked
//!   GET  /events?n=5&ms=1000   server-sent events, one every `ms`
use std::{collections::HashMap, convert::Infallible, fmt::Write, net::IpAddr, time::Duration};

use axum::{
    body::Body,
    extract::{Query, Request},
    http::header::CONTENT_TYPE,
    response::{
        sse::{Event, Sse},
        IntoResponse, Response,
    },
    routing::{get, post},
    serve::ListenerExt,
    Router,
};
use futures_util::stream::{self, Stream};

type Params = Query<HashMap<String, String>>;

fn param(q: &HashMap<String, String>, name: &str, default: u64) -> u64 {
    q.get(name).and_then(|v| v.parse().ok()).unwrap_or(default)
}

async fn hello() -> &'static str {
    "Hello from STC coroutines!\n"
}

async fn stream_buf(Query(q): Params) -> Response {
    let n = param(&q, "n", 10);
    let mut s = String::with_capacity(n as usize * 12);
    for i in 1..=n {
        let _ = writeln!(s, "line {i}");
    }
    let body = Body::from_stream(stream::once(async move { Ok::<_, Infallible>(s) }));
    ([(CONTENT_TYPE, "text/plain")], body).into_response()
}

async fn stream_items(Query(q): Params) -> Response {
    let n = param(&q, "n", 10);
    let items = stream::iter((1..=n).map(|i| Ok::<_, Infallible>(format!("line {i}\n"))));
    ([(CONTENT_TYPE, "text/plain")], Body::from_stream(items)).into_response()
}

async fn echo(req: Request) -> Response {
    let ctype = req.headers().get(CONTENT_TYPE).cloned();
    let mut resp = Response::new(Body::from_stream(req.into_body().into_data_stream()));
    if let Some(ct) = ctype {
        resp.headers_mut().insert(CONTENT_TYPE, ct);
    }
    resp
}

async fn events(Query(q): Params) -> Sse<impl Stream<Item = Result<Event, Infallible>>> {
    let n = param(&q, "n", 5);
    let ms = param(&q, "ms", 1000);
    let ticks = stream::unfold(1u64, move |i| async move {
        if i > n {
            return None;
        }
        if i > 1 {
            tokio::time::sleep(Duration::from_millis(ms)).await;
        }
        let ev = Event::default().id(i.to_string()).data(format!("tick {i}"));
        Some((Ok(ev), i + 1))
    });
    Sse::new(ticks)
}

fn main() {
    let mut bind = String::from("0.0.0.0");
    let mut positional = Vec::new();
    for arg in std::env::args().skip(1) {
        if let Some(b) = arg.strip_prefix("--bind=") {
            bind = b.to_string();
        } else if !arg.starts_with("--") {
            positional.push(arg); // (cerveur's other options don't apply here)
        }
    }
    let port: u16 = positional.first().and_then(|p| p.parse().ok()).unwrap_or(8080);
    let threads: usize = positional
        .get(1)
        .and_then(|t| t.parse().ok())
        .unwrap_or_else(|| std::thread::available_parallelism().map(|n| n.get()).unwrap_or(1));
    let ip: IpAddr = bind.parse().expect("--bind: an IPv4 or IPv6 address");

    let runtime = tokio::runtime::Builder::new_multi_thread()
        .worker_threads(threads)
        .enable_all()
        .build()
        .expect("tokio runtime");
    runtime.block_on(async move {
        let app = Router::new()
            .route("/", get(hello))
            .route("/stream", get(stream_buf))
            .route("/stream-items", get(stream_items))
            .route("/echo", post(echo))
            .route("/events", get(events));
        let listener = tokio::net::TcpListener::bind((ip, port))
            .await
            .expect("bind")
            .tap_io(|tcp| {
                let _ = tcp.set_nodelay(true); // as cerveur: no Nagle delay on small writes
            });
        println!("axum listening on {bind} port {port} with {threads} worker thread(s)");
        axum::serve(listener, app).await.expect("serve");
    });
}
