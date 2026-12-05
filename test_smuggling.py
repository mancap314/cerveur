"""Request smuggling and framing tests (cases in smuggling_cases.py).

  python test_smuggling.py PORT     cerveur alone, on 127.0.0.1:PORT (run_tests.sh)
  python test_smuggling.py --stack  through nginx, Caddy and HAProxy, with
                                    deploy/start_test_stack.sh running

Alone: every "reject" case gets a 4xx/5xx and the connection is closed, so
nothing after it (the marker) is read as a request; every "accept" case gets
a 2xx. Through a proxy, what matters is that the proxy and cerveur agree on
where each request ends: if cerveur served a marker (its access log says so),
the client must have received that marker's answer through the proxy too.
Otherwise the proxy forwarded the marker as body bytes and cerveur read it as
a request: a desync, which is how a request gets smuggled.
"""
import json, os, socket, ssl, sys, time
from smuggling_cases import CASES, marker

passed = failed = 0
def check(name, cond, detail=""):
    global passed, failed
    if cond: passed += 1; print(f"  PASS {name}")
    else: failed += 1; print(f"  FAIL {name}  {str(detail)[:300]}")

def read_all(s, timeout):
    """Everything the peer sends until it closes or goes quiet; and whether it closed."""
    s.settimeout(timeout)
    buf = b""
    try:
        while True:
            d = s.recv(65536)
            if not d: return buf, True
            buf += d
    except (socket.timeout, TimeoutError, ssl.SSLError): return buf, False
    except (ConnectionResetError, ConnectionAbortedError): return buf, True

def responses(buf):
    """(status, body) of each response in buf (Content-Length or chunked;
    what's left of a cut-off response is ignored)."""
    out = []
    while b"\r\n\r\n" in buf:
        head, rest = buf.split(b"\r\n\r\n", 1)
        lines = head.split(b"\r\n")
        try: status = int(lines[0].split()[1])
        except (IndexError, ValueError): break
        h = {}
        for l in lines[1:]:
            if b":" in l:
                k, v = l.split(b":", 1); h[k.strip().lower()] = v.strip()
        if b"content-length" in h:
            n = int(h[b"content-length"]); body, buf = rest[:n], rest[n:]
        elif h.get(b"transfer-encoding", b"").lower() == b"chunked":
            body = b""
            while b"\r\n" in rest:
                line, rest = rest.split(b"\r\n", 1)
                n = int(line.split(b";")[0], 16)
                body += rest[:n]; rest = rest[n + 2:]
                if n == 0:
                    rest = rest[rest.find(b"\r\n") + 2:] if not rest.startswith(b"\r\n") else rest[2:]
                    break
            buf = rest
        else:
            body, buf = rest, b""
        out.append((status, body))
    return out

def send_case(name, raw, open_conn, tag):
    m = marker(f"{name}{tag}")
    data = raw % len(m) + m if name == "get_with_body" else raw + m
    s = open_conn()
    s.sendall(data)
    buf, closed = read_all(s, 2)
    s.close()
    return responses(buf), closed

def alone(port):
    print(f"Smuggling and framing cases, cerveur alone (port {port})")
    open_conn = lambda: socket.create_connection(("127.0.0.1", port), timeout=5)
    for name, raw, expect, what in CASES:
        rs, closed = send_case(name, raw, open_conn, "")
        statuses = [st for st, _ in rs]
        first = statuses[0] if statuses else None
        served_marker = len(rs) > 1
        if expect == "reject" or (expect == "either" and first is not None and first >= 400):
            ok = first is not None and first >= 400 and closed and not served_marker
            check(f"{what}: rejected ({first}), connection closed, nothing after it read", ok, (statuses, closed))
        elif name == "get_with_body":
            check(f"{what}: one 2xx, the body stays a body", statuses == [200], statuses)
        else:                       # accepted: the marker is a pipelined request of its own
            ok = first is not None and 200 <= first < 300 and statuses[1:] == [404]
            check(f"{what}: accepted ({first}), then the next request", ok, statuses)

def stack():
    """Through each proxy of deploy/start_test_stack.sh (TLS in front)."""
    T = "/tmp/stack"
    proxies = [("nginx", 8443, f"{T}/a_access.log"), ("caddy", 8444, f"{T}/a_access.log"),
               ("haproxy", 8445, f"{T}/b_access.log")]
    ctx = ssl.create_default_context(); ctx.check_hostname = False; ctx.verify_mode = ssl.CERT_NONE
    ctx.set_alpn_protocols(["http/1.1"])
    for proxy, port, log in proxies:
        print(f"Smuggling and framing cases through {proxy} (port {port})")
        def open_conn():
            raw = socket.create_connection(("127.0.0.1", port), timeout=5)
            return ctx.wrap_socket(raw, server_hostname="localhost")
        seen = {}
        for name, raw, expect, what in CASES:
            rs, closed = send_case(name, raw, open_conn, f"-{proxy}")
            seen[name] = rs
        time.sleep(0.6)                               # the access log's writer hands lines over every 50 ms
        served = set()
        with open(log, encoding="utf-8", errors="replace") as f:
            for line in f:
                try: path = json.loads(line).get("path", "")
                except ValueError: continue
                if path.startswith("/smuggled-") and path.endswith(f"-{proxy}"):
                    served.add(path[len("/smuggled-"):-len(f"-{proxy}")])
        for name, raw, expect, what in CASES:
            rs = seen[name]
            got_marker = any(st == 404 and b"not found" in body for st, body in rs)
            check(f"{proxy}, {what}: proxy and cerveur agree ({'marker served' if name in served else 'no marker'})",
                  name not in served or got_marker, [st for st, _ in rs])
            if name == "get_with_body":
                check(f"{proxy}, {what}: the body stayed a body", name not in served, [st for st, _ in rs])

if __name__ == "__main__":
    if sys.argv[1:] == ["--stack"]: stack()
    else: alone(int(sys.argv[1]))
    print(f"\n{passed} passed, {failed} failed")
    sys.exit(1 if failed else 0)
