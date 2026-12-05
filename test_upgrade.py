"""Upgrades without refusing a connection (Linux): --handoff and systemd
socket activation.

    python3 test_upgrade.py ./server [port]

Starts its own servers. While one server hands its listening sockets to the
next, a client keeps making requests on new connections: none may fail.
"""
import http.client, os, shutil, socket, subprocess, sys, tempfile, threading, time

SERVER = os.path.abspath(sys.argv[1])
PORT = int(sys.argv[2]) if len(sys.argv) > 2 else 18600
passed = failed = 0


def check(name, cond, detail=""):
    global passed, failed
    if cond: passed += 1; print(f"  PASS {name}")
    else: failed += 1; print(f"  FAIL {name}  {detail}")


if os.name == "nt":
    print("SKIP: handoff and socket activation are Linux only\n\n0 passed, 0 failed")
    sys.exit(0)


def wait_port(port):
    for _ in range(200):
        try:
            socket.create_connection(("127.0.0.1", port), timeout=1).close(); return
        except OSError: time.sleep(0.05)
    raise RuntimeError("server didn't start")


def get(port, path="/users/1"):
    c = http.client.HTTPConnection("127.0.0.1", port, timeout=5)
    c.request("GET", path)
    r = c.getresponse(); r.read(); c.close()
    return r.status


class Server:
    """A server process whose output is collected."""
    def __init__(self, *args):
        self.p = subprocess.Popen([SERVER, *args], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        self.out = []
        threading.Thread(target=self._read, daemon=True).start()
    def _read(self):
        for line in self.p.stdout: self.out.append(line)
    def text(self): return "".join(self.out)
    def wait_line(self, s, limit=10):
        t0 = time.time()
        while time.time() - t0 < limit:
            if s in self.text(): return True
            time.sleep(0.05)
        return False
    def stop(self):
        if self.p.poll() is None:
            self.p.terminate()
            try: self.p.wait(timeout=10)
            except subprocess.TimeoutExpired: self.p.kill(); self.p.wait()


def stuck(srv):
    """What a server that should have exited is doing: its output, and each
    thread's kernel wait (and stacks, if gdb is there)."""
    out = srv.text()[-1500:]
    pid = srv.p.pid
    try:
        for t in sorted(os.listdir(f"/proc/{pid}/task")):
            comm = open(f"/proc/{pid}/task/{t}/comm").read().strip()
            wchan = open(f"/proc/{pid}/task/{t}/wchan").read().strip()
            out += f"\n  thread {t} {comm}: {wchan}"
    except OSError as e:
        out += f"\n  (/proc: {e})"
    if shutil.which("gdb"):
        # (attaching to a process that isn't our child needs root under Yama: CI has sudo)
        sudo = ["sudo", "-n"] if os.geteuid() != 0 and shutil.which("sudo") else []
        r = subprocess.run([*sudo, "gdb", "-batch", "-p", str(pid), "-ex", "thread apply all bt"],
                           capture_output=True, text=True, timeout=60)
        out += "\n" + r.stdout[-6000:]
    return out


class Load:
    """Requests on fresh connections, as fast as they go, until stopped."""
    def __init__(self, port):
        self.port, self.ok, self.errors, self.stopping = port, 0, [], False
        self.t = threading.Thread(target=self._run, daemon=True); self.t.start()
    def _run(self):
        while not self.stopping:
            try:
                st = get(self.port)
                if st == 200: self.ok += 1
                else: self.errors.append(st)
            except Exception as e:
                self.errors.append(repr(e))
    def stop(self):
        self.stopping = True; self.t.join()


print("--handoff: two upgrades in a row under load")
sock = os.path.join(tempfile.mkdtemp(), "cerveur.sock")
args = ["--bind=127.0.0.1", f"--handoff={sock}", "--drain-ms=1000", "--error-log=off", str(PORT), "2"]
a = Server(*args)
b = c = None
try:
    wait_port(PORT)
    load = Load(PORT)
    time.sleep(0.5)
    b = Server(*args)
    check("the new server starts on the old one's sockets",
          b.wait_line("handed over by the running server") and b.wait_line("listening on"), b.text())
    try: a.p.wait(timeout=10)
    except subprocess.TimeoutExpired: pass
    check("the old server drains and exits", a.p.returncode == 0,
          (a.p.returncode, stuck(a) if a.p.returncode is None else a.text()[-300:]))
    check("... saying it handed over", "handed over to the new process" in a.text(), a.text()[-300:])
    time.sleep(0.5)
    c = Server(*args)                                  # and again, from the new one
    check("the next upgrade works too", c.wait_line("handed over by the running server"), c.text())
    try: b.p.wait(timeout=10)
    except subprocess.TimeoutExpired: pass
    check("... and the second server exits", b.p.returncode == 0,
          (b.p.returncode, stuck(b) if b.p.returncode is None else b.text()[-300:]))
    time.sleep(0.5)
    load.stop()
    check(f"no request failed during the upgrades ({load.ok} served)", not load.errors and load.ok > 50,
          load.errors[:5])
    check("the last server serves", get(PORT) == 200)
finally:
    for s in (a, b, c):
        if s: s.stop()

print("--handoff with nobody to take over from")
s = Server("--bind=127.0.0.1", f"--handoff={sock}", "--error-log=off", str(PORT + 1), "1")
try:
    wait_port(PORT + 1)
    check("a fresh start binds its own sockets", get(PORT + 1) == 200 and "handed over" not in s.text(), s.text())
finally:
    s.stop()

print("systemd socket activation")
tool = shutil.which("systemd-socket-activate")
if not tool:
    print("  SKIP (systemd-socket-activate not found)")
else:
    s = subprocess.Popen([tool, "-l", f"127.0.0.1:{PORT + 2}", SERVER, "--error-log=off", "9", "3"],
                         stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    try:
        time.sleep(0.5)
        codes = [get(PORT + 2) for _ in range(20)]
        check("served on the socket systemd opened (one socket, three reactors)", codes == [200] * 20, codes)
    finally:
        s.terminate()
        try: out = s.communicate(timeout=10)[0]
        except subprocess.TimeoutExpired: s.kill(); out = s.communicate()[0]
        check("it says where its socket came from", "systemd socket activation" in out, out[-400:])

print(f"\n{passed} passed, {failed} failed")
sys.exit(1 if failed else 0)
