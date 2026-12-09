"""Hooks (middleware), route groups, application state, error pages and the
built-in hooks (request IDs, CORS, security headers), on the demo's /api/
routes.

    python3 test_hooks.py ./server [port]        (Windows: server.exe)

Starts its own servers (on port, port + 1, ...) with the demo's server-wide
trace hooks turned on (DEMO_SERVER_HOOKS=1).
"""
import os, re, socket, subprocess, sys, tempfile, time

SERVER = os.path.abspath(sys.argv[1])
BASE = int(sys.argv[2]) if len(sys.argv) > 2 else 18500
passed = failed = 0
_port = [BASE]


def check(name, cond, detail=""):
    global passed, failed
    if cond: passed += 1; print(f"  PASS {name}")
    else: failed += 1; print(f"  FAIL {name}  {detail}")


class Server:
    def __init__(self, *flags, env=None):
        self.port = _port[0]; _port[0] += 1
        self.err = tempfile.TemporaryFile()
        e = dict(os.environ, DEMO_SERVER_HOOKS="1", **(env or {}))
        self.p = subprocess.Popen([SERVER, "--bind=127.0.0.1", *flags, str(self.port), "1"],
                                  stdout=subprocess.DEVNULL, stderr=self.err, env=e)
        for _ in range(100):
            try: socket.create_connection(("127.0.0.1", self.port), timeout=1).close(); break
            except OSError: time.sleep(0.05)
        time.sleep(0.2)
    def __enter__(self): return self
    def __exit__(self, *a):
        if sys.platform == "win32": self.p.kill()
        else: self.p.terminate()
        try: self.p.wait(timeout=20)
        except subprocess.TimeoutExpired: self.p.kill(); self.p.wait()
        self.err.seek(0)
        out = self.err.read().decode(errors="replace")
        if "Sanitizer" in out or "runtime error:" in out: check("no sanitizer report", False, out[-3000:])
    def conn(self):
        s = socket.create_connection(("127.0.0.1", self.port)); s.settimeout(10); return s
    def get(self, path, headers="", method="GET", body=b""):
        s = self.conn()
        s.sendall(f"{method} {path} HTTP/1.1\r\nHost: x\r\n{headers}".encode()
                  + (f"Content-Length: {len(body)}\r\n".encode() if body else b"") + b"\r\n" + body)
        r = read_response(s); s.close(); return r
    def stats(self):
        st, hs, b = self.get("/hooks-stats")
        out = {}
        for line in b.decode().splitlines():
            parts = line.split()
            out[parts[0]] = {k: int(v) for k, v in (p.split("=") for p in parts[1:])}
        return out


def read_response(s, buf=b""):
    """(status, [(name, value), ...] in order, body); status None if closed first."""
    try:
        while b"\r\n\r\n" not in buf:
            d = s.recv(65536)
            if not d: return None, [], b""
            buf += d
    except OSError: return None, [], b""
    head, _, rest = buf.partition(b"\r\n\r\n")
    lines = head.decode().split("\r\n")
    hs = [(k.strip().lower(), v.strip()) for k, v in (l.split(":", 1) for l in lines[1:])]
    st = int(lines[0].split()[1])
    n = int(dict(hs).get("content-length", 0)) if st not in (100, 204, 304) else 0
    while len(rest) < n:
        d = s.recv(65536)
        if not d: break
        rest += d
    return st, hs, rest[:n]


def values(hs, name): return [v for k, v in hs if k == name]
AUTH = "Authorization: Bearer demo\r\n"


print("hooks and groups")
with Server() as srv:
    st, hs, b = srv.get("/api/v2/ping", AUTH)
    check("before hooks run server, group, nested group, route", values(hs, "x-before") == ["server", "api", "v2", "route"],
          values(hs, "x-before"))
    check("on_response_head hooks run in the same order", values(hs, "x-head") == ["server", "api", "v2", "route"],
          values(hs, "x-head"))
    check("a nested group's route gets its group's data", st == 200 and b'"route_data":"v2-group"' in b, b)
    st, hs, b = srv.get("/")
    check("a route outside the groups gets only the server's hooks",
          values(hs, "x-before") == ["server"] and not values(hs, "x-content-type-options"), hs)

    st, hs, b = srv.get("/api/me")
    check("a before hook answers instead of the handler (401)",
          st == 401 and b == b'{"error":"unauthorized"}\n' and values(hs, "www-authenticate") == ["Bearer"], (st, b))
    st, hs, b = srv.get("/api/me", AUTH)
    rid = values(hs, "x-request-id")
    check("handler sees app state, route data, a hook's per-request value, the request ID",
          st == 200 and b'"user":"demo-user"' in b and b'"app":"cerveur demo"' in b and b'"route_data":"me-route"' in b
          and rid and f'"request_id":"{rid[0]}"'.encode() in b, (st, b, rid))

    s = srv.conn()
    s.sendall(b"POST /api/upload HTTP/1.1\r\nHost: x\r\nContent-Length: 1000000\r\nExpect: 100-continue\r\n\r\n")
    st, hs, b = read_response(s)
    s.settimeout(3)
    try: closed = s.recv(1) == b""
    except (socket.timeout, OSError): closed = isinstance(sys.exc_info()[1], OSError) and not isinstance(sys.exc_info()[1], socket.timeout)
    check("a refused upload with Expect: 100-continue gets 401, no 100 Continue, and is closed unread",
          st == 401 and closed, (st, closed))

    print("a hook that waits (before_async, calling a service with the HTTP client)")
    st, hs, b = srv.get("/account", AUTH)
    check("the hook asked the service, then the handler ran with the user it found",
          st == 200 and b == b'{"user":"demo-user"}\n', (st, b))
    st, hs, b = srv.get("/account", "Authorization: Bearer wrong\r\n")
    check("the service said no: the hook answers 401, the handler doesn't run",
          st == 401 and b == b'{"error":"unauthorized"}\n' and values(hs, "www-authenticate") == ["Bearer"], (st, b))
    s = srv.conn()                                 # several on one keep-alive connection
    rs = []
    for _ in range(3):
        s.sendall(b"GET /account HTTP/1.1\r\nHost: x\r\n" + AUTH.encode() + b"\r\n")
        rs.append(read_response(s)[0])
    s.close()
    check("one keep-alive connection, three requests through a waiting hook", rs == [200, 200, 200], rs)

    print("error pages")
    st, hs, b = srv.get("/api/nope")
    check("custom error page under /api/ (JSON)", st == 404 and b == b'{"error":404}\n', (st, b))
    st, hs, b = srv.get("/nope")
    check("built-in error page elsewhere", st == 404 and b == b"not found\n", (st, b))
    st, hs, b = srv.get("/api/me", AUTH, method="DELETE")
    check("405 keeps its Allow header with a custom page", st == 405 and values(hs, "allow") == ["GET"]
          and b == b'{"error":405}\n', (st, hs, b))

    print("CORS")
    pre = "Origin: https://app.example\r\nAccess-Control-Request-Method: POST\r\n"
    st, hs, b = srv.get("/api/upload", pre, method="OPTIONS")
    h = dict(hs)
    check("preflight from an allowed origin: 204 with the CORS headers (instead of 405)",
          st == 204 and h.get("access-control-allow-origin") == "https://app.example"
          and "POST" in h.get("access-control-allow-methods", "") and h.get("access-control-max-age") == "600"
          and h.get("vary") == "Origin" and "allow" not in h and "content-length" not in h, (st, hs))
    st, hs, b = srv.get("/api/upload", "Origin: https://evil.example\r\nAccess-Control-Request-Method: POST\r\n", method="OPTIONS")
    check("preflight from another origin: 403, no CORS headers",
          st == 403 and "access-control-allow-origin" not in dict(hs), (st, hs))
    st, hs, b = srv.get("/api/upload", "", method="OPTIONS")
    check("OPTIONS that isn't a preflight: still 405", st == 405, st)
    st, hs, b = srv.get("/api/me", AUTH + "Origin: https://app.example\r\n")
    check("allowed origin: Access-Control-Allow-Origin on the response",
          values(hs, "access-control-allow-origin") == ["https://app.example"], hs)
    st, hs, b = srv.get("/api/me", AUTH + "Origin: https://evil.example\r\n")
    check("other origin: not reflected", not values(hs, "access-control-allow-origin"), hs)

    print("security headers and request IDs")
    st, hs, b = srv.get("/api/me", AUTH + "X-Request-Id: client-chosen\r\nX-Forwarded-Proto: https\r\n")
    h = dict(hs)
    check("security headers on the group's responses", h.get("x-content-type-options") == "nosniff"
          and h.get("x-frame-options") == "DENY" and h.get("content-security-policy") == "default-src 'none'", hs)
    check("no HSTS over plain HTTP (an untrusted X-Forwarded-Proto doesn't count)", "strict-transport-security" not in h)
    check("an untrusted client's X-Request-Id is replaced",
          re.fullmatch(r"[0-9a-f]{8}-[0-9a-f]+-[0-9a-f]+", h.get("x-request-id", "")) is not None, h.get("x-request-id"))
    ids = {dict(srv.get("/api/me", AUTH)[1]).get("x-request-id") for _ in range(20)}
    check("generated request IDs are unique", len(ids) == 20, ids)

with Server("--trust-proxy=127.0.0.1") as srv:
    st, hs, b = srv.get("/api/me", AUTH + "X-Request-Id: from-proxy.42\r\nX-Forwarded-Proto: https\r\n")
    h = dict(hs)
    check("a trusted proxy's X-Request-Id is kept", h.get("x-request-id") == "from-proxy.42", h.get("x-request-id"))
    check("HSTS when a trusted proxy says https", h.get("strict-transport-security") == "max-age=31536000", h)
    st, hs, b = srv.get("/api/me", AUTH + "X-Request-Id: bad id!\r\n")
    check("... but not an invalid one", dict(hs).get("x-request-id", "").count("-") == 2, dict(hs).get("x-request-id"))

print("after hooks: exactly once per request")
with Server("--idle-timeout=1000") as srv:
    def api(): return srv.stats()["api"]
    a0 = api()
    srv.get("/api/me", AUTH)                                   # ok
    srv.get("/api/me")                                         # rejected (401)
    s = srv.conn()                                             # timeout: body stalls
    s.sendall(b"POST /api/upload HTTP/1.1\r\nHost: x\r\n" + AUTH.encode() + b"Content-Length: 1000\r\n\r\n0123456789")
    s.settimeout(5)
    try: s.recv(1)
    except OSError: pass
    s.close()
    s = srv.conn()                                             # client gone mid-stream
    s.sendall(b"GET /api/events?n=10&ms=200 HTTP/1.1\r\nHost: x\r\n" + AUTH.encode() + b"\r\n")
    s.recv(4096); s.close()
    time.sleep(1.0)
    a1 = api()
    d = {k: a1[k] - a0[k] for k in a1}
    check("ok, rejected, timeout and client_gone each counted once",
          d == {"ok": 1, "rejected": 1, "timeout": 1, "client_gone": 1, "too_slow": 0, "limit": 0, "shutdown": 0}, d)
    srv.get("/api/me", AUTH)
    last = srv.stats()["last"]
    check("after sees status and byte counts", last["status"] == 200 and last["in"] > 30 and last["out"] > 100, last)
    s0 = srv.stats()["server"]
    srv.get("/nope")
    s1 = srv.stats()["server"]
    check("server-wide after hooks see requests no route matched (404)",
          s1["rejected"] - s0["rejected"] == 1 and s1["ok"] - s0["ok"] == 1, (s0, s1))   # (+1 ok: the stats call)

print("startup checks")
p = subprocess.run([SERVER, "18999"], env=dict(os.environ, DEMO_BAD_ROUTES="1"), capture_output=True, text=True, timeout=10)
check("a bad route table stops the server with every mistake listed", p.returncode == 2
      and all(m in p.stderr for m in ["must start with '/'", "exactly one of handle", "appears twice",
                                       "'*' only in the last segment", "must end with '/'", "task_size"]), p.stderr)

print(f"\n{passed} passed, {failed} failed")
sys.exit(1 if failed else 0)
