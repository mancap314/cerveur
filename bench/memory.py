"""Memory per connection (Linux): the server's resident memory with N open
connections of one kind, minus its resident memory before them, divided by N.

  python3 bench/memory.py --server ./server --conns 100000
  python3 bench/memory.py --server ./server --conns 20000 --kinds ws

Kinds:
  idle  a keep-alive connection that has had one request (GET /) and waits
  ws    a WebSocket (GET /ws/echo) that waits for a message
  sse   an event stream (GET /events) that has sent its first event and waits

The server runs with 1 reactor and timeouts long enough that nothing is
closed while the connections are opened. Resident memory (VmRSS) counts only
the pages actually touched, which is what a server costs; the kernel's socket
buffers aren't in it. The connections come from several loopback addresses
(127.0.0.2, ...) so that local ports don't run out, and each kind starts a
new server. Needs a file descriptor limit above N for both processes (the
script lowers N if not, and says so).
"""
import argparse, base64, os, resource, socket, subprocess, sys, time

IP_BIND_ADDRESS_NO_PORT = 24

REQUESTS = {
    "idle": b"GET / HTTP/1.1\r\nHost: x\r\n\r\n",
    "ws": (b"GET /ws/echo HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
           b"Sec-WebSocket-Version: 13\r\nSec-WebSocket-Key: " + base64.b64encode(b"0123456789abcdef") + b"\r\n\r\n"),
    "sse": b"GET /events?n=1000000&ms=3600000 HTTP/1.1\r\nHost: x\r\n\r\n",
}
# what each kind has received once it is set up and waiting
DONE = {"idle": b"Hello from STC coroutines!\n", "ws": b"\r\n\r\n", "sse": b"data: tick 1\n\n"}


def rss_kb(pid):
    with open(f"/proc/{pid}/status") as f:
        for line in f:
            if line.startswith("VmRSS:"):
                return int(line.split()[1])
    raise RuntimeError("no VmRSS")


def wait_port(port, timeout=20):
    end = time.time() + timeout
    while time.time() < end:
        try:
            socket.create_connection(("127.0.0.1", port), timeout=1).close()
            return
        except OSError:
            time.sleep(0.1)
    raise RuntimeError("server didn't start")


def open_conn(kind, port, src):
    s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    s.setsockopt(socket.IPPROTO_IP, IP_BIND_ADDRESS_NO_PORT, 1)
    s.bind((src, 0))
    s.connect(("127.0.0.1", port))
    s.sendall(REQUESTS[kind])
    buf = b""
    s.settimeout(10)
    while DONE[kind] not in buf:
        d = s.recv(4096)
        if not d:
            raise RuntimeError(f"{kind}: closed after {buf[:80]!r}")
        buf += d
    return s


def measure(server, kind, n, port):
    args = [server, "--bind=127.0.0.1", "--blocking-threads=0", "--max-conns-per-ip=0",
            "--keepalive=3600000", "--idle-timeout=3600000", "--ws-ping=3600000", "--ws-pong=1800000",
            "--ws-stall=3600000", "--sse-keepalive=3600000", "--access-log=off", str(port), "1"]
    p = subprocess.Popen(args, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
    socks = []
    try:
        wait_port(port)
        for _ in range(3):                       # warm up: the first request's allocations
            open_conn(kind, port, "127.0.0.1").close()
        time.sleep(0.5)
        before = rss_kb(p.pid)
        t0 = time.time()
        for i in range(n):
            socks.append(open_conn(kind, port, f"127.0.0.{2 + i // 20000}"))
        time.sleep(1)
        after = rss_kb(p.pid)
        return before, after, time.time() - t0
    finally:
        for s in socks:
            s.close()
        p.terminate()
        try:
            p.wait(timeout=30)
        except subprocess.TimeoutExpired:
            p.kill()


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--server", default="./server")
    ap.add_argument("--conns", type=int, default=100000)
    ap.add_argument("--kinds", default="idle,ws,sse")
    ap.add_argument("--port", type=int, default=18500)
    a = ap.parse_args()
    soft, hard = resource.getrlimit(resource.RLIMIT_NOFILE)
    want = a.conns + 1000
    if soft < want:
        try:
            resource.setrlimit(resource.RLIMIT_NOFILE, (min(want, hard), hard))
        except (ValueError, OSError):
            pass
        soft = resource.getrlimit(resource.RLIMIT_NOFILE)[0]
    n = min(a.conns, soft - 1000)
    if n < a.conns:
        print(f"(file descriptor limit {soft}: {n} connections instead of {a.conns})")
    print(f"{'kind':6} {'connections':>11} {'RSS before':>12} {'RSS after':>12} {'per connection':>15}")
    for i, kind in enumerate(a.kinds.split(",")):
        before, after, secs = measure(a.server, kind, n, a.port + i)
        per = (after - before) * 1024 / n
        print(f"{kind:6} {n:>11,} {before:>9,} KB {after:>9,} KB {per:>12,.0f} B   ({secs:.0f} s to open)")
        sys.stdout.flush()


if __name__ == "__main__":
    main()
