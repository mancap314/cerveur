"""Limits against resource exhaustion: connections (global and per address),
requests per connection, slow clients, memory for buffered bodies, rate
limits, response headers that don't fit, running out of file descriptors.

    python3 test_limits.py ./server [port]        (Windows: server.exe)

Starts its own servers (from `port` up), each with the limits a check needs.
"""
import os, socket, subprocess, sys, tempfile, threading, time

SERVER = os.path.abspath(sys.argv[1])
BASE = int(sys.argv[2]) if len(sys.argv) > 2 else 18400
WIN = sys.platform == "win32"
passed = failed = 0
_port = [BASE]


def check(name, cond, detail=""):
    global passed, failed
    if cond: passed += 1; print(f"  PASS {name}")
    else: failed += 1; print(f"  FAIL {name}  {detail}")


class Server:
    def __init__(self, *flags, preexec=None, threads=1, env=None, server=None):
        self.port = _port[0]; _port[0] += 1
        self.err = tempfile.TemporaryFile()      # checked for sanitizer reports at the end
        self.p = subprocess.Popen([server or SERVER, "--bind=127.0.0.1", *flags, str(self.port), str(threads)],
                                  stdout=subprocess.DEVNULL, stderr=self.err, preexec_fn=preexec,
                                  env=dict(os.environ, **env) if env else None)
        for _ in range(100):         # ready? (a whole request, so its connection is
            try:                         # released before the checks count connections)
                s = socket.create_connection(("127.0.0.1", self.port), timeout=5)
                s.sendall(b"GET / HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n")
                while s.recv(65536): pass
                s.close(); break
            except OSError: time.sleep(0.05)
    def __enter__(self): return self
    def __exit__(self, *a):
        if WIN: self.p.kill()
        else: self.p.terminate()                # SIGTERM: sanitizers report leaks at exit
        try: self.p.wait(timeout=20)
        except subprocess.TimeoutExpired: self.p.kill(); self.p.wait()
        self.err.seek(0)
        out = self.err.read().decode(errors="replace")
        if "Sanitizer" in out or "runtime error:" in out:
            check("no sanitizer report", False, out[-3000:])
    def conn(self):
        s = socket.create_connection(("127.0.0.1", self.port)); s.settimeout(10); return s
    def stats(self):
        _, _, b = request(self.conn(), "GET /stats HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n")
        for line in b.decode().splitlines():
            if line.startswith("limits "):
                return {k: int(v) for k, v in (kv.split("=") for kv in line.split()[1:])}
        return {}


def read_response(s, buf=b""):
    """(status, headers, body, leftover); status None if the connection ended first."""
    try:
        while b"\r\n\r\n" not in buf:
            d = s.recv(65536)
            if not d: return None, {}, b"", b""
            buf += d
    except (ConnectionResetError, ConnectionAbortedError, socket.timeout):
        return None, {}, b"", b""
    head, _, rest = buf.partition(b"\r\n\r\n")
    lines = head.decode().split("\r\n")
    h = {k.strip().lower(): v.strip() for k, v in (l.split(":", 1) for l in lines[1:])}
    n = int(h.get("content-length", 0))
    while len(rest) < n:
        d = s.recv(65536)
        if not d: break
        rest += d
    return int(lines[0].split()[1]), h, rest[:n], rest[n:]


def request(s, raw):
    s.sendall(raw.encode() if isinstance(raw, str) else raw)
    st, h, b, _ = read_response(s)
    return st, h, b


GET = "GET / HTTP/1.1\r\nHost: x\r\n\r\n"


def is_closed(s, wait=2):
    """True if the server closed (or reset) the connection within `wait` s."""
    s.settimeout(wait)
    try:
        while True:
            d = s.recv(65536)
            if not d: return True
    except (ConnectionResetError, ConnectionAbortedError): return True
    except socket.timeout: return False


print("connections")
with Server("--max-connections=8", "--max-conns-per-ip=0") as srv:
    held = [srv.conn() for _ in range(8)]
    ok = all(request(s, GET)[0] == 200 for s in held)
    extra = srv.conn()
    extra.sendall(GET.encode())
    extra.settimeout(1.0)
    try: waited = extra.recv(1) == b""
    except socket.timeout: waited = True
    held.pop().close()
    extra.settimeout(5)
    st, _, _, _ = read_response(extra)
    check("max-connections: connection 9 waits in the backlog, then is served once one closes",
          ok and waited and st == 200, (ok, waited, st))
    for s in held + [extra]: s.close()
    time.sleep(0.3)
    check("... and the pause is counted", srv.stats().get("accept_paused_full", 0) >= 1)

with Server("--max-conns-per-ip=4") as srv:
    held = [srv.conn() for _ in range(4)]
    ok = all(request(s, GET)[0] == 200 for s in held)
    fifth = srv.conn()
    try: fifth.sendall(GET.encode())
    except OSError: pass
    st, _, _, _ = read_response(fifth)
    held.pop().close(); time.sleep(0.3)
    again = srv.conn()
    st2 = request(again, GET)[0]
    check("max-conns-per-ip: the 5th connection is refused, a new one works once one closes",
          ok and st is None and st2 == 200, (ok, st, st2))
    for s in held + [again]: s.close()
    time.sleep(0.3)
    stats = srv.stats()
    check("... and counted", stats.get("refused_per_ip", 0) >= 1, stats)

with Server("--proxy-protocol", "--max-conns-per-ip=2") as srv:
    def via_proxy(client):
        s = srv.conn()
        st = request(s, f"PROXY TCP4 {client} 10.0.0.1 40000 80\r\n" + GET)[0]
        return s, st
    a, sa = via_proxy("1.2.3.4"); b, sb = via_proxy("1.2.3.4"); c, sc = via_proxy("1.2.3.4")
    d, sd = via_proxy("5.6.7.8")
    check("behind a PROXY-protocol proxy: counted per client address, not per proxy",
          (sa, sb, sc, sd) == (200, 200, None, 200), (sa, sb, sc, sd))
    for s in (a, b, c, d): s.close()

with Server("--max-requests-per-conn=3") as srv:
    s = srv.conn()
    r = [read_response(s) if s.sendall(GET.encode()) is None else None for _ in range(3)]
    check("max-requests-per-conn: the 3rd response says Connection: close, then it closes",
          [x[0] for x in r] == [200] * 3 and r[2][1].get("connection") == "close"
          and "connection" not in r[0][1] and is_closed(s), [(x[0], x[1].get("connection")) for x in r])

print("slow clients")
def trickle(srv, path, total, chunk, every, results):
    s = srv.conn()
    try:
        s.sendall(f"POST {path} HTTP/1.1\r\nHost: x\r\nContent-Length: {total}\r\n\r\n".encode())
        sent = 0
        while sent < total:
            s.sendall(b"z" * min(chunk, total - sent)); sent += chunk
            time.sleep(every)
            s.setblocking(False)
            try:
                if s.recv(1, socket.MSG_PEEK): break    # answered already
            except (BlockingIOError, OSError): pass
            s.setblocking(True); s.settimeout(10)
    except OSError: pass
    s.setblocking(True); s.settimeout(10)
    results.append(read_response(s)[0]); s.close()

with Server("--body-min-rate=1000", "--min-rate-grace=1000") as srv:
    r = []; t0 = time.time(); trickle(srv, "/upload", 100000, 50, 0.1, r); t = time.time() - t0
    check("body-min-rate: a buffered body at 500 B/s gets 408", r == [408] and t < 5, (r, f"{t:.1f} s"))
    r = []; trickle(srv, "/count", 100000, 50, 0.1, r)
    check("body-min-rate: the same for a streaming handler", r == [408], r)
    r = []; trickle(srv, "/upload", 20000, 1000, 0.1, r)
    check("body-min-rate: a body at 10 KB/s goes through", r == [200], r)
    check("... counted", srv.stats().get("slow_body", 0) >= 2)

with Server("--body-timeout=1500", "--body-min-rate=0") as srv:
    r = []; t0 = time.time(); trickle(srv, "/upload", 30000, 500, 0.1, r); t = time.time() - t0
    check("body-timeout: a 6 s upload is cut off at 1.5 s with 408", r == [408] and 1.3 < t < 3.5, (r, f"{t:.1f} s"))

with Server("--response-min-rate=200000", "--min-rate-grace=1000", "--idle-timeout=1000") as srv:
    def fetch(read_slowly):
        s = socket.socket(); s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 16384)
        s.connect(("127.0.0.1", srv.port)); s.settimeout(10)
        s.sendall(b"GET /big?kb=65536 HTTP/1.1\r\nHost: x\r\n\r\n")
        got, t0 = 0, time.time()
        try:
            while time.time() - t0 < 30:
                d = s.recv(4096 if read_slowly else 1 << 20)
                if not d: break
                got += len(d)
                if read_slowly: time.sleep(0.1)
        except OSError: pass
        s.close(); return got, time.time() - t0
    got, t = fetch(True)
    check("response-min-rate: a client reading 40 KB/s is disconnected", got < 64 << 20 and t < 15, (got, f"{t:.1f} s"))
    got, t = fetch(False)
    check("response-min-rate: a fast client gets all 64 MB", got >= 64 << 20, got)
    check("... counted", srv.stats().get("slow_response", 0) >= 1)

print("memory for buffered bodies")
with Server("--max-buffered-total=1M", "--body-min-rate=0") as srv:
    stalled = []
    for _ in range(2):
        s = srv.conn()
        s.sendall(b"POST /upload HTTP/1.1\r\nHost: x\r\nContent-Length: 600000\r\n\r\n" + b"z" * 400000)
        stalled.append(s)
    time.sleep(0.5)
    st, h, _ = request(srv.conn(), "POST /upload HTTP/1.1\r\nHost: x\r\nContent-Length: 600000\r\n\r\n")
    check("max-buffered-total: a third large upload gets 503 + Retry-After", st == 503 and h.get("retry-after") == "1", (st, h))
    for s in stalled: s.close()
    time.sleep(0.5)
    st, _, _ = request(srv.conn(), b"POST /upload HTTP/1.1\r\nHost: x\r\nContent-Length: 600000\r\n\r\n" + b"z" * 600000)
    check("... and uploads work again once memory is released", st == 200, st)

print("rate limits")
with Server("--rate-limit=5", "--rate-burst=5") as srv:
    time.sleep(0.5)                     # the start-up probe took one request of the burst
    s = srv.conn()
    sts = [request(s, GET)[:2] for _ in range(6)]
    check("rate-limit: 5 requests at once pass, the 6th gets 429 with Retry-After",
          [x[0] for x in sts] == [200] * 5 + [429] and int(sts[5][1].get("retry-after", 0)) >= 1, sts[5])
    time.sleep(0.5)
    check("... and one more is allowed 0.5 s later", request(srv.conn(), "GET /nope HTTP/1.1\r\nHost: x\r\n\r\n")[0] == 404)
with Server("--rate-limit=50", "--rate-burst=50", threads=4) as srv:
    codes, lock = [], threading.Lock()
    def client():
        s = srv.conn()
        for _ in range(25):
            st = request(s, GET)[0]
            with lock: codes.append(st)
            if st != 200: break
        s.close()
    t0 = time.time()
    ts = [threading.Thread(target=client) for _ in range(8)]
    for t in ts: t.start()
    for t in ts: t.join()
    budget = 50 + (time.time() - t0) * 50 + 2
    check("rate-limit shared by 4 reactors: no more than burst + rate x time pass",
          0 < codes.count(200) <= budget and 429 in codes, (codes.count(200), round(budget)))
with Server() as srv:
    s = srv.conn()
    sts = [request(s, "GET /limited HTTP/1.1\r\nHost: x\r\n\r\n")[0] for _ in range(4)]
    check("a route's own limit (burst 3): the 4th gets 429; other routes are unaffected",
          sts == [200, 200, 200, 429] and request(s, GET)[0] == 200, sts)
    s = srv.conn()
    sts = []
    for _ in range(15):
        try: sts.append(request(s, "GET /limited HTTP/1.1\r\nHost: x\r\n\r\n")[0])
        except OSError: sts.append(None)
    check("10 rejections in a row close the connection", sts.count(429) == 10 and sts[-1] is None, sts)

print("response headers")
with Server() as srv:
    st, h, b = request(srv.conn(), "GET /headers?n=5 HTTP/1.1\r\nHost: x\r\n\r\n")
    check("headers that fit are sent", st == 200 and h.get("x-demo-4", "").startswith("a value"), st)
    st, h, b = request(srv.conn(), "GET /headers?n=200 HTTP/1.1\r\nHost: x\r\n\r\n")
    check("headers that don't fit: 500 instead of a response missing some", st == 500 and "x-demo-0" not in h, (st, list(h)[:5]))

FAULT_SERVER = os.environ.get("FAULT_SERVER")   # a build with -DFAULT_ACCEPT (Windows)
if WIN and FAULT_SERVER:
    print("accepting fails (Windows, fault injection)")
    def cpu_seconds(p):
        import ctypes
        from ctypes import wintypes
        t = [wintypes.FILETIME() for _ in range(4)]
        ctypes.windll.kernel32.GetProcessTimes(int(p._handle), *[ctypes.byref(x) for x in t])
        secs = lambda f: ((f.dwHighDateTime << 32) | f.dwLowDateTime) / 1e7
        return secs(t[2]) + secs(t[3])
    with Server("--max-conns-per-ip=0", "--blocking-threads=0", server=os.path.abspath(FAULT_SERVER),
                env={"CERVEUR_FAULT_ACCEPT": "60"}) as srv:
        c0, t0 = cpu_seconds(srv.p), time.time()
        sts = []
        for _ in range(40):                 # each accept's re-post fails until 60 failures are used up
            try: sts.append(request(srv.conn(), "GET / HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n")[0])
            except OSError as e: sts.append(repr(e))
        used, dt = cpu_seconds(srv.p) - c0, time.time() - t0
        check("failed AcceptEx posts are retried: every connection is served", sts == [200] * 40, sts)
        check("... without spinning (CPU < 0.5 s)", used < 0.5, f"{used:.2f} s CPU in {dt:.1f} s")
        check("... and the failures are counted", srv.stats().get("accept_paused_error", 0) >= 1)

if not WIN:
    print("out of file descriptors (Linux)")
    import resource
    def low_fds(): resource.setrlimit(resource.RLIMIT_NOFILE, (64, 64))
    with Server("--max-connections=1000", "--max-conns-per-ip=0", "--blocking-threads=0", preexec=low_fds) as srv:
        socks = []
        for _ in range(100):
            try: socks.append(socket.create_connection(("127.0.0.1", srv.port), timeout=2))
            except OSError: break
        def cpu():
            f = open(f"/proc/{srv.p.pid}/stat").read().rsplit(")", 1)[1].split()
            return (int(f[11]) + int(f[12])) / os.sysconf("SC_CLK_TCK")
        c0 = cpu(); time.sleep(2); used = cpu() - c0
        check("at the descriptor limit the server doesn't spin (CPU < 0.3 s in 2 s)", used < 0.3, f"{used:.2f} s")
        for s in socks: s.close()
        time.sleep(0.5)
        st = None
        for _ in range(20):
            try: st = request(srv.conn(), GET)[0]; break
            except OSError: time.sleep(0.2)
        check("... and serves again once descriptors are free", st == 200, st)
        check("... the pauses are counted", srv.stats().get("accept_paused_error", 0) >= 1)

print(f"\n{passed} passed, {failed} failed")
sys.exit(1 if failed else 0)
