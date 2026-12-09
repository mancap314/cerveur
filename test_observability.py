"""Logs, metrics and health checks: access-log lines and their escaping,
error-log rate limiting, Prometheus metrics, /readyz during a drain, and
logging that never blocks the server.

    python3 test_observability.py ./server [port]        (Windows: server.exe)

Starts its own servers (from `port` up), each with an admin listener.
"""
import json, os, re, signal, socket, subprocess, sys, tempfile, threading, time

SERVER = os.path.abspath(sys.argv[1])
BASE = int(sys.argv[2]) if len(sys.argv) > 2 else 18600
WIN = sys.platform == "win32"
passed = failed = 0
_port = [BASE]
TMP = tempfile.mkdtemp(prefix="cerveur-obs-")


def check(name, cond, detail=""):
    global passed, failed
    if cond: passed += 1; print(f"  PASS {name}")
    else: failed += 1; print(f"  FAIL {name}  {detail}")


class Server:
    def __init__(self, *flags, stdout=subprocess.DEVNULL):
        self.port = _port[0]; self.admin = _port[0] + 1; _port[0] += 2
        self.access = os.path.join(TMP, f"access-{self.port}.log")
        self.errors = os.path.join(TMP, f"error-{self.port}.log")
        args = [SERVER, "--bind=127.0.0.1", f"--admin=127.0.0.1:{self.admin}", *flags, str(self.port), "1"]
        if not any(f.startswith("--access-log=") for f in flags): args.insert(2, f"--access-log={self.access}")
        if not any(f.startswith("--error-log=") for f in flags): args.insert(2, f"--error-log={self.errors}")
        self.p = subprocess.Popen(args, stdout=stdout, stderr=subprocess.DEVNULL,
                                  creationflags=subprocess.CREATE_NEW_PROCESS_GROUP if WIN else 0)
        for _ in range(100):
            try: socket.create_connection(("127.0.0.1", self.admin), timeout=1).close(); break
            except OSError: time.sleep(0.05)
    def __enter__(self): return self
    def __exit__(self, *a):
        try: self.p.kill()
        except OSError: pass
        self.p.wait()
    def stop(self):
        """Ask for a graceful shutdown (SIGTERM; Windows: Ctrl+Break)."""
        os.kill(self.p.pid, signal.CTRL_BREAK_EVENT if WIN else signal.SIGTERM)
    def req(self, raw, port=None):
        s = socket.create_connection(("127.0.0.1", port or self.port), timeout=10)
        s.sendall(raw if isinstance(raw, bytes) else raw.encode())
        out = b""
        try:
            while True:
                d = s.recv(65536)
                if not d: break
                out += d
                if b"\r\n\r\n" in out:
                    head, _, body = out.partition(b"\r\n\r\n")
                    m = re.search(rb"content-length: *(\d+)", head, re.I)
                    if m and len(body) >= int(m.group(1)): break
        except OSError: pass
        s.close()
        return out
    def get(self, path, headers=""):
        return self.req(f"GET {path} HTTP/1.1\r\nHost: x\r\n{headers}Connection: close\r\n\r\n")
    def admin_get(self, path):
        out = self.req(f"GET {path} HTTP/1.1\r\nHost: x\r\n\r\n", port=self.admin)
        st = int(out.split(b" ", 2)[1]) if out.startswith(b"HTTP/1.1") else None
        return st, out.partition(b"\r\n\r\n")[2].decode(errors="replace")
    def metrics(self, settled=False):
        """The metrics; with settled, once the in-progress gauge is back to 0 (a
        request is counted just after its response goes out, so a scrape right
        after a response may come in between)."""
        for _ in range(50):
            st, body = self.admin_get("/metrics")
            m = {}
            for line in body.splitlines():
                if line and not line.startswith("#"):
                    name, _, v = line.rpartition(" ")
                    m[name] = float(v)
            if not settled or m.get("cerveur_requests_in_progress", 0) == 0:
                break
            time.sleep(0.02)
        return body, m


def lines(path, wait=0.5):
    time.sleep(wait)                     # buffers are handed to the writer every 100 ms
    try: return [l for l in open(path, encoding="utf-8", errors="replace").read().split("\n") if l]
    except FileNotFoundError: return []


print("access log")
with Server() as srv:
    srv.get("/users/42?token=secret")
    srv.get("/nope")
    srv.get("/api/me", "Authorization: Bearer demo\r\n")
    ls = lines(srv.access)
    recs = []
    for l in ls:
        try: recs.append(json.loads(l))
        except ValueError: pass
    check("one JSON line per request", len(ls) == 3 and len(recs) == 3, ls)
    r = recs[0] if recs else {}
    check("fields: ts, client, method, path, status, bytes, duration, outcome, ua",
          all(k in r for k in ("ts", "reactor", "conn", "client", "method", "path", "status", "bytes_in",
                               "bytes_out", "dur_us", "outcome", "ua", "migrated"))
          and r.get("path") == "/users/42" and r.get("status") == 200 and r.get("outcome") == "ok", r)
    check("no query string by default (it may hold tokens)", "secret" not in "\n".join(ls))
    check("404 logged as rejected; request ID when the hook set one",
          len(recs) == 3 and recs[1]["status"] == 404 and recs[1]["outcome"] == "rejected" and "req_id" in recs[2], recs)
    # (llhttp refuses quotes and raw high bytes in the request target, but
    # passes them through in header values)
    raw = (b'GET /users/x HTTP/1.1\r\nHost: x\r\nUser-Agent: q"uote\\back\xc3\x28\xff \t tab\r\n'
           b"Connection: close\r\n\r\n")
    srv.req(raw)
    last = lines(srv.access)[-1]
    try: rec = json.loads(last); ok = True
    except ValueError: rec, ok = {}, False
    check("hostile user agent (quotes, backslash, invalid UTF-8): still one valid JSON line",
          ok and rec.get("status") == 200 and rec.get("ua", "").startswith('q"uote\\back�(�'), last)
    srv.get("/users/" + "x" * 3000)
    rec = json.loads(lines(srv.access)[-1])
    check("long paths are cut (at 1 KB)", len(rec["path"]) <= 1024 and rec["path"].endswith("..."), len(rec["path"]))

TP = "traceparent: 00-0af7651916cd43dd8448eb211c80319c-b7ad6b7169203331-01\r\n"
with Server("--trust-proxy=127.0.0.1") as srv:
    srv.get("/users/1", TP)
    srv.get("/users/2")
    recs = [json.loads(l) for l in lines(srv.access)]
    check("trace_id: a trusted proxy's traceparent is logged; none without one",
          len(recs) == 2 and recs[0].get("trace_id") == "0af7651916cd43dd8448eb211c80319c"
          and "trace_id" not in recs[1], recs)
with Server() as srv:
    srv.get("/users/1", TP)
    recs = [json.loads(l) for l in lines(srv.access)]
    check("trace_id: an untrusted peer's traceparent is not", len(recs) == 1 and "trace_id" not in recs[0], recs)
with Server("--log-format=text", "--trust-proxy=127.0.0.1") as srv:
    srv.get("/users/1", TP)
    ls = lines(srv.access)
    check("text format: trace=<id>", len(ls) == 1 and ls[0].endswith(" trace=0af7651916cd43dd8448eb211c80319c"), ls)

with Server("--log-format=text", "--log-query", "--access-log-sample=10") as srv:
    for _ in range(100): srv.get("/users/1?q=1")
    for _ in range(5): srv.get("/nope")
    ls = lines(srv.access)
    check("text format, close to the common log format",
          bool(ls) and re.match(r'^127\.0\.0\.1 - - \[\S+Z\] "GET /users/1\?q=1" 200 \d+ \d+us "[^"]*" - ok$', ls[0]), ls[:1])
    check("--access-log-sample=10: 1 in 10 successes, every error",
          sum(" 200 " in l for l in ls) == 10 and sum(" 404 " in l for l in ls) == 5, len(ls))

print("error log")
with Server("--max-conns-per-ip=1") as srv:
    held = socket.create_connection(("127.0.0.1", srv.port))
    held.sendall(b"GET / HTTP/1.1\r\nHost: x\r\n\r\n"); held.recv(4096)
    for _ in range(50):
        try:
            s = socket.create_connection(("127.0.0.1", srv.port)); s.recv(10); s.close()
        except OSError: pass
    ls = lines(srv.errors, wait=0.3)
    recs = [json.loads(l) for l in ls]
    # (counted per second: a burst that straddles a second gets up to 10 on each side)
    check("limit events are logged, rate-limited (at most 10 a second per message)",
          1 <= len(recs) <= 20 and all(r["level"] == "info" and "per_ip" in r["msg"] for r in recs), ls)
    time.sleep(1.1)
    try:
        s = socket.create_connection(("127.0.0.1", srv.port)); s.recv(10); s.close()
    except OSError: pass
    recs = [json.loads(l) for l in lines(srv.errors, wait=0.3)]
    check("... and a later line says how many were suppressed",
          sum(r.get("suppressed_before", 0) for r in recs) >= 50 - len(recs) - 1, recs[-3:] if recs else recs)
    held.close()
    _, m = srv.metrics()
    check("refusals appear in the metrics", m.get('cerveur_limit_events_total{event="refused_per_ip"}', 0) >= 50, m.get('cerveur_limit_events_total{event="refused_per_ip"}'))

with Server("--log-level=debug", "--idle-timeout=500", "--blocking-threads=1") as srv:
    srv.req(b"GARBAGE / HTTP/9.9\r\n\r\n")
    s = socket.create_connection(("127.0.0.1", srv.port))       # a body that never comes
    s.sendall(b"POST /upload HTTP/1.1\r\nHost: x\r\nContent-Length: 10\r\n\r\n")
    time.sleep(1.2); s.close()
    ts = [threading.Thread(target=lambda: srv.get("/blocking?ms=20")) for _ in range(80)]
    for t in ts: t.start()
    for t in ts: t.join()
    msgs = [json.loads(l)["msg"] for l in lines(srv.errors)]
    check("debug: malformed requests are logged with llhttp's reason", any(m.startswith("malformed request (") for m in msgs), msgs[:5])
    check("debug: requests that end early are logged with how", any(m.startswith("request ended early (timeout)") for m in msgs), msgs[:5])
    check("warn: the blocking-job queue growing past 64 is logged",
          any(m.startswith("blocking-job queue reached 64 jobs") for m in msgs), msgs[-5:])

print("metrics and health")
with Server() as srv:
    for _ in range(7): srv.get("/users/1")
    srv.get("/nope"); srv.get("/nope")
    body, m = srv.metrics(settled=True)
    check("Prometheus text: every sample line is name{labels} value",
          all(re.match(r'^[a-z_]+(\{[^}]*\})? [0-9.e+-]+$', l) for l in body.splitlines() if l and not l.startswith("#")))
    check("requests by route and status class",
          m.get('cerveur_requests_total{route="GET /users/:id",code="2xx"}') == 7
          and m.get('cerveur_requests_total{route="(none)",code="4xx"}') == 2, {k: v for k, v in m.items() if "requests_total" in k})
    check("duration histogram: cumulative, +Inf = count",
          m.get('cerveur_request_duration_seconds_bucket{route="GET /users/:id",le="+Inf"}') == 7
          == m.get('cerveur_request_duration_seconds_count{route="GET /users/:id"}'))
    check("outcomes and bytes", m.get('cerveur_request_outcomes_total{outcome="ok"}') == 7
          and m.get('cerveur_request_outcomes_total{outcome="rejected"}') == 2 and m.get("cerveur_sent_bytes_total", 0) > 0)
    check("request-head histogram counts every request with a head",
          m.get('cerveur_request_head_seconds_bucket{le="+Inf"}') == 9, m.get('cerveur_request_head_seconds_bucket{le="+Inf"}'))
    check("connections accepted and closed are counted",
          m.get("cerveur_connections_closed_total", 0) >= 9 and m.get("cerveur_connections_accepted_total", 0) >= 9)
    srv.get("/blocking?ms=10")
    import asyncio
    try:
        import websockets
        async def two_subscribers():
            async with websockets.connect(f"ws://127.0.0.1:{srv.port}/ws/chat/a") as a, \
                       websockets.connect(f"ws://127.0.0.1:{srv.port}/ws/chat/b") as b:
                await asyncio.sleep(0.3)
                return srv.metrics()[1]
        m2 = asyncio.run(two_subscribers())
        check("pub/sub gauges: topics and subscriptions",
              m2.get("cerveur_pubsub_topics") == 2 and m2.get("cerveur_pubsub_subscriptions") == 2,
              (m2.get("cerveur_pubsub_topics"), m2.get("cerveur_pubsub_subscriptions")))
    except ImportError:
        print("  SKIP pub/sub gauges (pip install websockets)")
    time.sleep(0.5)
    _, m3 = srv.metrics()
    check("blocking jobs: finished count and queue-wait histogram",
          m3.get("cerveur_jobs_finished_total") == 1 and m3.get('cerveur_job_queue_wait_seconds_bucket{le="+Inf"}') == 1
          and m3.get("cerveur_pubsub_subscriptions") == 0, (m3.get("cerveur_jobs_finished_total"), m3.get("cerveur_pubsub_subscriptions")))
    check("/healthz and /readyz", srv.admin_get("/healthz") == (200, "ok\n") and srv.admin_get("/readyz") == (200, "ready\n"))
    check("the admin listener serves nothing else", srv.admin_get("/users/1")[0] == 404)
    st, _ = srv.admin_get("/metrics")
    check("the public port has no /metrics", b" 404 " in srv.get("/metrics"))

with Server("--drain-ms=1500") as srv:
    srv.stop()
    time.sleep(0.3)
    st, _ = srv.admin_get("/readyz")
    served = b" 200 " in srv.get("/")
    check("on shutdown, /readyz says 503 during the drain, requests still served", st == 503 and served, (st, served))
    try: srv.p.wait(timeout=10); stopped = True
    except subprocess.TimeoutExpired: stopped = False
    check("... and then it stops", stopped)

print("logging never blocks")
with Server("--access-log=stdout", stdout=subprocess.PIPE) as srv:     # a pipe nobody reads
    t0 = time.time()
    def load():
        s = socket.create_connection(("127.0.0.1", srv.port)); s.settimeout(10)
        for _ in range(3000):
            s.sendall(b"GET /users/1 HTTP/1.1\r\nHost: x\r\nUser-Agent: " + b"u" * 200 + b"\r\n\r\n")
            buf = b""
            while b"\r\n\r\n" not in buf or not buf.endswith(b"\n"): buf += s.recv(65536)
        s.close()
    ts = [threading.Thread(target=load) for _ in range(4)]
    for t in ts: t.start()
    for t in ts: t.join()
    dt = time.time() - t0
    _, m = srv.metrics()
    check("12,000 requests go through while the log output is stuck", dt < 60, f"{dt:.1f} s")
    check("... and the lines that didn't fit are counted as dropped", m.get("cerveur_log_dropped_total", 0) > 0,
          m.get("cerveur_log_dropped_total"))

if not WIN and not os.environ.get("TSAN_OPTIONS"):    # (ThreadSanitizer intercepts sigwait: skipped there)
    print("log rotation (SIGHUP)")
    with Server() as srv:
        srv.get("/users/1"); time.sleep(0.3)
        os.rename(srv.access, srv.access + ".1")
        srv.p.send_signal(signal.SIGHUP); time.sleep(0.3)
        srv.get("/users/2")
        found = False
        for _ in range(25):                  # (slow under sanitizers: poll)
            if any("/users/2" in l for l in lines(srv.access, wait=0.2)): found = True; break
        check("SIGHUP reopens the log files", found)

print(f"\n{passed} passed, {failed} failed")
sys.exit(1 if failed else 0)
