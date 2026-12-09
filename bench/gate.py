"""Performance regression gate that doesn't depend on timing (Linux).

Wall-clock benchmarks are too noisy on shared CI machines to catch a 3%
regression, so this counts work instead:

  - instructions per request, with the server running under valgrind's
    callgrind. Each scenario runs twice, with N1 and N2 requests; the
    difference divided by N2 - N1 cancels startup and shutdown.
  - system calls per request, from a server built with -DIO_STATS (its /stats
    route counts them), run normally.

    python3 bench/gate.py --server ./server --iostats-server ./server_io
    python3 bench/gate.py ... --update          # record the current values as the reference

It fails (exit 1) if instructions per request grow by more than --max-growth
(default 3%) or system calls per request by more than 0.05 over the values in
bench/reference.json. Scenarios without a reference are reported, not checked.
The server runs with 1 reactor and --blocking-threads=0, so nothing else runs
in the background.
"""
import argparse, glob, json, os, re, socket, subprocess, sys, tempfile, time

HERE = os.path.dirname(os.path.abspath(__file__))
REQ = b"GET / HTTP/1.1\r\nHost: x\r\n\r\n"
REQ_CLOSE = b"GET / HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n"


def wait_port(port, timeout):
    end = time.time() + timeout
    while time.time() < end:
        try:
            socket.create_connection(("127.0.0.1", port), timeout=1).close()
            return
        except OSError:
            time.sleep(0.2)
    raise RuntimeError(f"server didn't start on port {port}")


def read_response(s, buf):
    """Read one response with a Content-Length body; return leftover bytes."""
    while b"\r\n\r\n" not in buf:
        d = s.recv(65536)
        if not d:
            raise EOFError
        buf += d
    head, _, rest = buf.partition(b"\r\n\r\n")
    n = 0
    for line in head.split(b"\r\n")[1:]:
        k, _, v = line.partition(b":")
        if k.strip().lower() == b"content-length":
            n = int(v)
    while len(rest) < n:
        d = s.recv(65536)
        if not d:
            raise EOFError
        rest += d
    if not head.startswith(b"HTTP/1.1 200"):
        raise RuntimeError(f"unexpected response: {head[:40]!r}")
    return rest[n:]


def keepalive(port, n, conns=4):
    """n requests round-robin over a few keep-alive connections, one at a time."""
    socks = [socket.create_connection(("127.0.0.1", port)) for _ in range(conns)]
    bufs = [b""] * conns
    for i in range(n):
        k = i % conns
        socks[k].sendall(REQ)
        bufs[k] = read_response(socks[k], bufs[k])
    for s in socks:
        s.close()


REQ_ROUTES = b"GET /many/r49/7 HTTP/1.1\r\nHost: x\r\n\r\n"


def routes(port, n):
    """n keep-alive requests for the last of 100 more routes (the demo's /many/ group)."""
    s = socket.create_connection(("127.0.0.1", port))
    buf = b""
    for _ in range(n):
        s.sendall(REQ_ROUTES)
        buf = read_response(s, buf)
    s.close()


def newconn(port, n):
    """n requests, each on a new connection that the server closes."""
    for _ in range(n):
        s = socket.create_connection(("127.0.0.1", port))
        s.sendall(REQ_CLOSE)
        read_response(s, b"")
        while s.recv(65536):
            pass
        s.close()


def read_chunked(s, buf):
    """Read one chunked response; return (body length, leftover bytes)."""
    while b"\r\n\r\n" not in buf:
        buf += s.recv(65536)
    head, _, buf = buf.partition(b"\r\n\r\n")
    if not head.startswith(b"HTTP/1.1 200"):
        raise RuntimeError(f"unexpected response: {head[:40]!r}")
    total = 0
    while True:
        while b"\r\n" not in buf:
            buf += s.recv(65536)
        line, _, buf = buf.partition(b"\r\n")
        n = int(line.split(b";")[0], 16)
        while len(buf) < n + 2:
            buf += s.recv(65536)
        total += n
        buf = buf[n + 2:]
        if n == 0:
            return total, buf


def stream(port, n):
    """n requests for GET /stream?n=2000 (2000 formatted lines, chunked), one at a time."""
    s = socket.create_connection(("127.0.0.1", port))
    buf = b""
    for _ in range(n):
        s.sendall(b"GET /stream?n=2000 HTTP/1.1\r\nHost: x\r\n\r\n")
        size, buf = read_chunked(s, buf)
        if size < 15000:
            raise RuntimeError(f"short /stream response: {size} bytes")
    s.close()


ECHO_BODY = bytes(range(256)) * 256      # 64 KB


def echo(port, n):
    """n POSTs of 64 KB to /echo (streamed back, chunked), one at a time."""
    s = socket.create_connection(("127.0.0.1", port))
    buf = b""
    head = f"POST /echo HTTP/1.1\r\nHost: x\r\nContent-Length: {len(ECHO_BODY)}\r\n\r\n".encode()
    for _ in range(n):
        s.sendall(head + ECHO_BODY)
        size, buf = read_chunked(s, buf)
        if size != len(ECHO_BODY):
            raise RuntimeError(f"/echo sent back {size} bytes")
    s.close()


SCENARIOS = {"keepalive": (keepalive, 1000, 6000), "newconn": (newconn, 300, 1800),
             "routes": (routes, 1000, 6000)}
# Measured only when asked (--scenarios), never checked against the reference.
EXTRA_SCENARIOS = {"stream": (stream, 20, 120), "echo": (echo, 100, 600)}


SERVER_ENV = {}                         # --server-env: environment for the server
VERBOSE_SYSCALLS = False                # print the breakdown (with --scenarios)


def start(cmd, port, timeout):
    p = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE,
                         env=dict(os.environ, **SERVER_ENV) if SERVER_ENV else None)
    try:
        wait_port(port, timeout)
    except Exception:
        p.kill()
        raise
    return p


def stop(p):
    p.terminate()                       # SIGTERM: graceful shutdown, callgrind writes its file
    try:
        _, err = p.communicate(timeout=120)
    except subprocess.TimeoutExpired:
        p.kill()
        raise RuntimeError("server didn't stop")
    return err.decode(errors="replace")


PROFILE = None                          # --profile: print where the instructions go
SERVER_ARGS = []                        # --server-args: options for the server (e.g. a feature on)
ANNOTATE = []                           # --annotate: source files to show per line (with --profile)
THREADS = False                         # --threads: also count the busiest thread alone


def instructions(server, port, fn, n):
    """Total instructions the server executed while serving n requests."""
    with tempfile.TemporaryDirectory() as d:
        out = os.path.join(d, "cg.out")
        p = start(["valgrind", "--tool=callgrind", f"--callgrind-out-file={out}",
                   *(["--separate-threads=yes"] if THREADS else []),
                   server, "--bind=127.0.0.1", "--blocking-threads=0", *SERVER_ARGS, str(port), "1"], port, 60)
        try:
            fn(port, n)
        finally:
            err = stop(p)
        files = glob.glob(out + "*")
        if not files:
            raise RuntimeError("callgrind wrote no output:\n" + err)
        def file_total(f):
            t = 0
            for line in open(f):
                if line.startswith(("summary:", "totals:")):
                    t = max(t, int(line.split()[1]))
            return t
        files.sort(key=file_total, reverse=True)    # (profiles: the busiest thread, the reactor)
        if PROFILE and n == PROFILE[1]:
            r = subprocess.run(["callgrind_annotate", "--inclusive=no", "--threshold=99", files[0]],
                               capture_output=True, text=True)
            lines = [l for l in r.stdout.splitlines() if l.strip()][:45]
            print(f"--- {PROFILE[0]}: {n} requests, {server}, self instructions by function", flush=True)
            print("\n".join(lines), flush=True)
            for src in ANNOTATE:                # per line, per request: the lines that cost
                r = subprocess.run(["callgrind_annotate", "--auto=no", files[0], src],
                                   capture_output=True, text=True)
                print(f"--- {PROFILE[0]}: {src}, instructions per request by line", flush=True)
                for line in r.stdout.splitlines():
                    m = re.match(r"^\s*([\d,]+)\s(.*)$", line)
                    if m and int(m.group(1).replace(",", "")) / n >= 2:
                        print(f"  {int(m.group(1).replace(',', '')) / n:8.1f}  {m.group(2)[:110]}", flush=True)
        per_thread = []                 # one file per thread with --separate-threads; one otherwise
        for f in files:
            t = 0
            for line in open(f):
                if line.startswith(("summary:", "totals:")):
                    t = max(t, int(line.split()[1]))
            per_thread.append(t)
        if THREADS:                     # (all threads, the busiest: the reactor's, the request path)
            return sum(per_thread), max(per_thread)
        return max(per_thread)


def stats(port):
    s = socket.create_connection(("127.0.0.1", port), timeout=10)
    s.sendall(b"GET /stats HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n")
    out = b""
    while d := s.recv(65536):
        out += d
    s.close()
    io = {}
    for line in out.partition(b"\r\n\r\n")[2].decode().splitlines():
        if line.startswith("served_by="):
            io["requests"] = int(line.split("total_requests=")[1].split()[0])
        elif line.startswith("io "):
            io.update((k, int(v)) for k, v in (kv.split("=") for kv in line.split()[1:]))
    return io


def syscalls(server, port, fn, n):
    """System calls per request (recv + send + epoll_ctl + epoll_wait + accept)."""
    p = start([server, "--bind=127.0.0.1", "--blocking-threads=0", *SERVER_ARGS, str(port), "1"], port, 10)
    try:
        before = stats(port)
        fn(port, n)
        after = stats(port)
    finally:
        stop(p)
    reqs = after["requests"] - before["requests"] - 1          # minus our first /stats
    keys = ("recv", "send", "mod", "wait", "accept")
    if not all(k in after for k in keys):
        raise RuntimeError("the --iostats-server build has no I/O counters (build it with -DIO_STATS)")
    if VERBOSE_SYSCALLS:
        print("    syscalls per request: " + ", ".join(
            f"{k}={(after[k] - before[k]) / reqs:.2f}" for k in after if k != "requests"), flush=True)
    return sum(after[k] - before[k] for k in keys) / reqs


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--server", default="./server", help="normal build, run under callgrind")
    ap.add_argument("--iostats-server", help="build with -DIO_STATS, for system call counts")
    ap.add_argument("--reference", default=os.path.join(HERE, "reference.json"))
    ap.add_argument("--max-growth", type=float, default=0.03, help="allowed instruction growth (0.03 = 3%%)")
    ap.add_argument("--port", type=int, default=18300)
    ap.add_argument("--update", action="store_true", help="write the measured values as the reference")
    ap.add_argument("--server-args", default="",
                    help="extra server options, e.g. '--access-log=/dev/null' to measure a feature's cost")
    ap.add_argument("--server-env", action="append", default=[], metavar="NAME=VALUE",
                    help="environment variable for the server (repeatable)")
    ap.add_argument("--scenarios", default="",
                    help="comma-separated scenarios to run instead of the gate's (keepalive, newconn, "
                         "stream, echo); for information: nothing is checked")
    ap.add_argument("--annotate", action="append", default=[], metavar="FILE",
                    help="with --profile: per-line instructions in this source file (repeatable)")
    ap.add_argument("--threads", action="store_true",
                    help="also report the busiest thread's instructions (the reactor's: the request "
                         "path), next to all threads' (for information: nothing is checked)")
    ap.add_argument("--profile", action="store_true",
                    help="also print, per scenario, the functions the instructions go to")
    args = ap.parse_args()
    global PROFILE, SERVER_ARGS, THREADS
    SERVER_ARGS = args.server_args.split()
    ANNOTATE.extend(args.annotate)
    THREADS = args.threads
    SERVER_ENV.update(kv.split("=", 1) for kv in args.server_env)

    ref = json.load(open(args.reference)) if os.path.exists(args.reference) else {}
    got, failed = {}, False
    chosen = dict(SCENARIOS)
    global VERBOSE_SYSCALLS
    VERBOSE_SYSCALLS = bool(args.scenarios)
    if args.scenarios:
        every = {**SCENARIOS, **EXTRA_SCENARIOS}
        chosen = {name: every[name] for name in args.scenarios.split(",")}
        ref = {}                                # (information only)
    for name, (fn, n1, n2) in chosen.items():
        PROFILE = (name, n2) if args.profile else None
        i1 = instructions(args.server, args.port, fn, n1)
        i2 = instructions(args.server, args.port, fn, n2)
        if THREADS:
            got[f"{name}.request_path_instructions"] = round((i2[1] - i1[1]) / (n2 - n1), 1)
            i1, i2 = i1[0], i2[0]
        got[f"{name}.instructions"] = round((i2 - i1) / (n2 - n1), 1)
        if args.iostats_server:
            got[f"{name}.syscalls"] = round(syscalls(args.iostats_server, args.port, fn, n2), 3)

    for key, v in got.items():
        old = ref.get(key)
        if old is None:
            print(f"  {key:24} {v:>12,.3f}   (no reference)")
            continue
        if key.endswith(".instructions"):
            growth = v / old - 1
            bad = growth > args.max_growth
            print(f"  {key:24} {v:>12,.1f}   reference {old:,.1f}  {growth:+.1%}{'  FAIL' if bad else ''}")
        else:
            bad = v > old + 0.05
            print(f"  {key:24} {v:>12,.3f}   reference {old:,.3f}  {v - old:+.3f}{'  FAIL' if bad else ''}")
        failed |= bad

    if args.update:
        json.dump(got, open(args.reference, "w"), indent=2)
        print(f"reference written to {args.reference}")
        return 0
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
