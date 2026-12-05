"""Settings: command-line parsing and checks, and timeouts set at run time.

    python3 test_config.py ./server [port]        (Windows: server.exe)

Starts its own servers (on port and port + 1), so it doesn't need one running.
"""
import asyncio, os, socket, subprocess, sys, time

SERVER = os.path.abspath(sys.argv[1])
PORT = int(sys.argv[2]) if len(sys.argv) > 2 else 18190
passed = failed = 0


def check(name, cond, detail=""):
    global passed, failed
    if cond: passed += 1; print(f"  PASS {name}")
    else: failed += 1; print(f"  FAIL {name}  {detail}")


def run(*args):
    p = subprocess.run([SERVER, *args], capture_output=True, text=True, timeout=10)
    return p.returncode, p.stdout, p.stderr


def wait_port(port):
    for _ in range(100):
        try:
            socket.create_connection(("127.0.0.1", port), timeout=1).close(); return
        except OSError: time.sleep(0.05)
    raise RuntimeError("server didn't start")


def closed_after(s, limit=10):
    """Seconds until the server closes the connection (reading and discarding)."""
    t0 = time.time(); s.settimeout(limit)
    try:
        while s.recv(65536): pass
    except (socket.timeout, ConnectionResetError): pass
    return time.time() - t0


print("command line")
rc, out, err = run("--print-config", "--header-timeout=5000", "--body-limit=4M", "--trust-proxy=10.0.0.0/8", "9000", "3")
check("--print-config shows the settings and exits 0",
      rc == 0 and "header_timeout_ms = 5000" in out and "body_limit = 4194304" in out and "port = 9000" in out
      and "threads = 3" in out and "trust_proxy = 10.0.0.0/8" in out, out + err)
rc, out, err = run("--help")
check("--help exits 0 and lists the options", rc == 0 and "--idle-timeout=MS" in err and "--ws-max-message=SIZE" in err)
bad = [
    (["--header-timeout=abc"], "expected a whole number"),
    (["--header-timeout=50"], "from 100"),
    (["--body-limit=4X"], "K, M, G"),
    (["--keepalive=1000"], "keepalive_ms (1000) must be at least header_timeout_ms"),
    (["--ws-ping=2000", "--ws-pong=3000"], "ws_pong_ms (3000) must be less than ws_ping_ms"),
    (["--trust-proxy=1.2.3.4/99"], "invalid trust_proxy entry"),
    (["--bind=nope"], "invalid setting: bind"),
    (["70000"], "port: expected"),
    (["80", "2", "3"], "unexpected argument"),
    (["--no-such-option"], "usage:"),
]
for args, msg in bad:
    rc, out, err = run(*args, "--print-config")
    check(f"rejected with a message: {' '.join(args)}", rc == 2 and msg in err, f"rc={rc} {err!r}")

print("timeouts set at run time (header 1 s, idle 1.5 s, keep-alive 2 s)")
srv = subprocess.Popen([SERVER, "--bind=127.0.0.1", "--header-timeout=1000", "--idle-timeout=1500",
                        "--keepalive=2000", "--ws-max-message=1000", str(PORT), "1"],
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
try:
    wait_port(PORT)
    s = socket.create_connection(("127.0.0.1", PORT))
    t = closed_after(s)
    check("silent connection closed after the header timeout", 0.8 < t < 2.0, f"{t:.2f} s")

    s = socket.create_connection(("127.0.0.1", PORT)); t0 = time.time()
    try:
        for ch in b"GET / HTTP/1.1\r\nHost: x\r\nX-Slow: " + b"a" * 100:
            s.send(bytes([ch])); time.sleep(0.1)
            if time.time() - t0 > 5: break
    except OSError: pass
    t = time.time() - t0 + closed_after(s)
    check("a head sent one byte every 100 ms is still cut off at the header timeout", 0.8 < t < 2.2, f"{t:.2f} s")

    s = socket.create_connection(("127.0.0.1", PORT))
    s.sendall(b"POST /upload HTTP/1.1\r\nHost: x\r\nContent-Length: 100\r\n\r\n0123456789")
    t = closed_after(s)
    check("body stalled mid-way: closed after the idle timeout", 1.2 < t < 2.8, f"{t:.2f} s")

    s = socket.create_connection(("127.0.0.1", PORT))
    s.sendall(b"GET / HTTP/1.1\r\nHost: x\r\n\r\n")
    data = b""
    while b"\r\n\r\n" not in data: data += s.recv(4096)
    t = closed_after(s)
    check("idle keep-alive connection closed after keepalive (checked every header timeout)",
          1.8 < t < 3.5, f"{t:.2f} s")

    try:
        import websockets
        async def big_message():
            async with websockets.connect(f"ws://127.0.0.1:{PORT}/ws/echo", max_size=None) as ws:
                await ws.send("x" * 2000)
                try:
                    await ws.recv()
                except websockets.ConnectionClosed as e:
                    return e.rcvd.code if e.rcvd else None
        code = asyncio.run(big_message())
        check("--ws-max-message: a larger message closes with 1009", code == 1009, code)
    except ImportError:
        print("  SKIP --ws-max-message (pip install websockets)")
    check("server still running", srv.poll() is None)
finally:
    srv.kill(); srv.wait()

print(f"\n{passed} passed, {failed} failed")
sys.exit(1 if failed else 0)
