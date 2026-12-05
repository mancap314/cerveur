# Running cerveur on a Linux machine

Step-by-step instructions to fetch the project on a Linux machine, build it,
run every test, and do what could not be done on the Windows development
laptop: the Linux benchmark (`docs/PLAN.md`, phase 0 and "Done when").

Written for Ubuntu 24.04 (also fine on Debian 12 or another recent
Debian-based system). Run every command from a normal user account with
`sudo` rights, in **bash** (in zsh, `$LLHTTP` below isn't split into its
three file names; start `bash` first). Each step says what you should see;
if you see something else, stop and keep the output. Results of a run on
Debian 12: [LINUX_RESULTS.md](LINUX_RESULTS.md).

| Steps | Needed for | Time |
|---|---|---|
| 1-5 | Building and the test suites (the essentials) | ~10 min |
| 6 | Tests under sanitizers | ~10 min |
| 7 | Tests behind nginx, Caddy and HAProxy | ~5 min |
| 8 | The performance gate (instruction counts) | ~3 min |
| 9 | The Linux benchmark | ~20 min |
| 10 | Sending the results back | ~2 min |
| 11 | The comparison with Axum (after step 9) | ~20 min |

---

## 1. Install the tools

```sh
sudo apt-get update
sudo apt-get install -y build-essential clang git curl ca-certificates \
    python3 python3-venv valgrind nginx haproxy openssl
```

nginx starts itself as a system service after installation; it is not
needed as one (step 7 starts its own), so stop it so that it doesn't hold
port 80:

```sh
sudo systemctl disable --now nginx
```

Check: `gcc --version`, `clang --version`, `python3 --version` (3.10 or
later), `valgrind --version` all print a version.

## 2. Get the code

```sh
git clone https://github.com/mancap314/cerveur.git
cd cerveur
git checkout production-readiness
git log --oneline -1
```

The work is on the `production-readiness` branch, not `main`. If the
repository is private, `git clone` asks for credentials: log in first with
`gh auth login` (GitHub CLI) or use an SSH key and
`git clone git@github.com:mancap314/cerveur.git`.

All the commands below run from this `cerveur` directory.

## 3. Dependencies

```sh
deploy/fetch_deps.sh
```

Expected last line: `dependencies ready: stc/coroutine.h (STC 581b925fbe), llhttp/ (release/v9.4.3)`.
It downloads STC's coroutine header (checked against its SHA-256) and
llhttp, at the versions the server is tested with.

The test suites need Python's `websockets` package, in a virtual
environment (Ubuntu doesn't allow `pip install` system-wide):

```sh
python3 -m venv .venv
. .venv/bin/activate
pip install websockets
```

Keep this virtual environment active (`. .venv/bin/activate` again in any
new terminal) for steps 5 to 9.

## 4. Build

The same as CI: warnings are errors in the server's own code.

Run the commands of this guide in bash. In zsh, `$LLHTTP` isn't split
into three file names (gcc then reports `No such file or directory`);
write `$=LLHTTP` there instead.

```sh
LLHTTP="llhttp/src/api.c llhttp/src/http.c llhttp/src/llhttp.c"
gcc -std=gnu11 -O2 -Wall -Wextra -Wno-unused-parameter -Wno-sign-compare -Werror \
    -pthread -Illhttp/include -c server.c -o server.o
gcc -std=gnu11 -O2 -pthread -Illhttp/include -o server server.o $LLHTTP
./server --print-config | head -3
```

Expected: no warnings, then `bind = 0.0.0.0`, `port = 8080`, `threads = ...`.

The library build and the C++ example (only there to check that `server.h`
works from C++):

```sh
gcc -std=gnu11 -O2 -Wall -Wextra -Wno-unused-parameter -Wno-sign-compare -Werror \
    -pthread -Illhttp/include -DSERVER_NO_MAIN -c server.c -o lib.o
gcc -std=gnu11 -O2 -pthread -Illhttp/include -c $LLHTTP
g++ -std=c++17 -O2 -Wall -pthread -Illhttp/include example.cpp lib.o api.o http.o llhttp.o -o example
```

Expected: no output, and an `example` binary.

## 5. Run the test suites

```sh
deploy/run_tests.sh ./server 2>&1 | tee test-results.txt
echo "exit status: $?"
```

It starts the server, runs the seven suites (HTTP, WebSockets, pub/sub,
settings, limits, hooks, logs and metrics), and stops the server with
SIGTERM. Takes about 3 minutes. Expected: every suite ends with
`N passed, 0 failed`, and the exit status is 0:

```sh
grep -E "passed|FAIL|died|Sanitizer" test-results.txt
```

The limits suite includes two checks that only run on Linux: the server
doesn't spin at 100% CPU when it runs out of file descriptors, and serves
again once descriptors are free; and the logs suite checks log rotation on
SIGHUP.

Known: `test_ws.py` has two timing checks ("200 concurrent sleeping handlers
finish together", "clients leaving mid-sleep are noticed at once") that can
fail on a busy machine. If one of them fails, run the suite again on an idle
machine before reporting it.

## 6. Tests under sanitizers

AddressSanitizer + UndefinedBehaviorSanitizer:

```sh
clang -std=gnu11 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=undefined \
    -fno-omit-frame-pointer -pthread -Illhttp/include -o server_asan server.c $LLHTTP
ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 UBSAN_OPTIONS=print_stacktrace=1 \
    deploy/run_tests.sh ./server_asan 2>&1 | tee test-asan.txt
```

ThreadSanitizer (slower; timing checks may fail under it, data races may not):

```sh
clang -std=gnu11 -O1 -g -fsanitize=thread -pthread -Illhttp/include -o server_tsan server.c $LLHTTP
TSAN_OPTIONS=halt_on_error=1:second_deadlock_stack=1 \
    deploy/run_tests.sh ./server_tsan 2>&1 | tee test-tsan.txt
```

Expected: no line containing `Sanitizer` or `runtime error` in either file:

```sh
grep -E "Sanitizer|runtime error" test-asan.txt test-tsan.txt
```

(no output means clean).

## 7. Tests behind nginx, Caddy and HAProxy

Caddy isn't in Ubuntu's packages; install the same version as CI:

```sh
curl -sSfL https://github.com/caddyserver/caddy/releases/download/v2.8.4/caddy_2.8.4_linux_amd64.tar.gz \
    | tar -xz caddy && sudo mv caddy /usr/local/bin/
deploy/build_test_server.sh                 # ./server_t, with shortened timers
sudo deploy/start_test_stack.sh             # 3 servers + nginx (8443), Caddy (8444), HAProxy (8445)
python3 test_proxy.py 2>&1 | tee test-proxy.txt
```

Expected: `45 passed, 0 failed` (approximately: the count may have grown).
Afterwards, stop everything the stack started:

```sh
sudo pkill -x server_t; sudo pkill -x nginx; sudo pkill -x caddy; sudo pkill -x haproxy
```

On an ARM machine, take the `linux_arm64` Caddy archive instead.

## 8. The performance gate

Counts the instructions and system calls of each request under valgrind and
compares them with `bench/reference.json` (recorded by CI with Ubuntu
24.04's gcc: with another compiler version, differences of a few percent are
expected and don't mean a regression).

```sh
gcc -std=gnu11 -O2 -g -pthread -Illhttp/include -o server server.c $LLHTTP
gcc -std=gnu11 -O2 -pthread -Illhttp/include -DIO_STATS -o server_io server.c $LLHTTP
python3 bench/gate.py --server ./server --iostats-server ./server_io 2>&1 | tee gate.txt
```

Expected: four lines (`keepalive.instructions`, `keepalive.syscalls`,
`newconn.instructions`, `newconn.syscalls`), each with its change against the
reference.

## 9. The Linux benchmark (the open task)

This is what the Windows laptop couldn't do. It measures throughput,
latency and CPU per request with the `oha` load generator, with the server
and the load generator pinned to separate CPUs.

**Needs at least 4 CPUs** (the server on CPUs 0-1, oha on CPUs 2-3; check
with `nproc`). A dedicated machine or VM gives meaningful numbers; a busy
shared one doesn't. Close other programs while it runs.

Prepare:

```sh
curl -sSfL -o oha https://github.com/hatoo/oha/releases/latest/download/oha-linux-amd64
chmod +x oha && ./oha --version
# Optional but recommended: steady CPU frequency during the run
sudo apt-get install -y linux-tools-common linux-tools-$(uname -r) && \
    sudo cpupower frequency-set -g performance
```

(On ARM, download `oha-linux-arm64` instead.)

Build the server as the README benchmarks do, and run the baseline:

```sh
gcc -std=gnu11 -O2 -pthread -Illhttp/include -o server server.c $LLHTTP
python3 bench.py --oha ./oha --save bench/baseline-linux.json 2>&1 | tee bench-linux.txt
```

About 2 minutes. Expected: a line per scenario (`hello`, `newconn`,
`stream`, `echo`, `sse-gap`) with `rps`, latencies and `cpu_*_us`, and
`errors=0` everywhere.

Then compare with 0.1.0, alternating the two builds (single runs are too
noisy to compare; this is how the README says to do it):

```sh
git worktree add /tmp/cerveur-0.1 ed69156     # the commit before the production-readiness work
cp -r stc llhttp /tmp/cerveur-0.1/
(cd /tmp/cerveur-0.1 && gcc -std=gnu11 -O2 -pthread -Illhttp/include -o server server.c \
    llhttp/src/api.c llhttp/src/http.c llhttp/src/llhttp.c)
for round in 1 2 3; do
  for build in ./server /tmp/cerveur-0.1/server; do
    echo "== round $round: $build"
    python3 bench.py --oha ./oha --server "$build" --only hello,newconn,stream,echo
  done
done 2>&1 | tee bench-alternating.txt
git worktree remove --force /tmp/cerveur-0.1
```

About 12 minutes.

## 10. Send the results back

These files hold everything needed:

```
test-results.txt  test-asan.txt  test-tsan.txt  test-proxy.txt
gate.txt  bench-linux.txt  bench-alternating.txt  bench/baseline-linux.json
```

Either copy them to the development machine (e.g. with `scp`), or commit the
baseline to the branch, if this machine can push:

```sh
git add bench/baseline-linux.json
git commit -m "Linux benchmark baseline"
git push origin production-readiness
```

and paste the `.txt` files (or their `grep -E "passed|FAIL"` lines and the
benchmark tables) into the conversation, so the README and `docs/PLAN.md`
can be updated with the Linux numbers.

## 11. The comparison with Axum

The same benchmark against a minimal [Axum](https://github.com/tokio-rs/axum)
0.8 server with the same endpoints (`bench/axum/`, Rust), as the README's
Windows comparison did. Same conditions as step 9 (an idle machine, the
`performance` governor if you set it, oha in `./oha`).

Install Rust for your user (no `sudo` needed), and build the server:

```sh
curl --proto '=https' --tlsv1.2 -sSf https://sh.rustup.rs | sh -s -- -y --profile minimal
. "$HOME/.cargo/env"
cargo build --release --manifest-path bench/axum/Cargo.toml
bench/axum/target/release/cerveur-axum-bench --bind=127.0.0.1 18999 2 &
sleep 1; curl -s 127.0.0.1:18999/; kill %1
```

Expected: the build ends with `Finished release`, then
`Hello from STC coroutines!`.

Run the two servers alternately, three rounds:

```sh
gcc -std=gnu11 -O2 -pthread -Illhttp/include -o server server.c $LLHTTP
for round in 1 2 3; do
  for build in ./server bench/axum/target/release/cerveur-axum-bench; do
    echo "== round $round: $build"
    python3 bench.py --oha ./oha --server "$build" --only hello,newconn,stream,echo
  done
done 2>&1 | tee bench-axum.txt
```

About 12 minutes. Then the variant where Axum sends one chunk per line
(a stream of items, the slow case in the README's Windows table):

```sh
for build in ./server bench/axum/target/release/cerveur-axum-bench; do
  echo "== $build"
  python3 - "$build" <<'EOF'
import subprocess, sys, time, socket
srv = subprocess.Popen([sys.argv[1], "--bind=127.0.0.1", "18998", "2"], stdout=subprocess.DEVNULL)
time.sleep(1)
path = "/stream?n=2000" if "axum" not in sys.argv[1] else "/stream-items?n=2000"
out = subprocess.run(["./oha", "-z", "5s", "--no-tui", "-c", "16", f"http://127.0.0.1:18998{path}"],
                     capture_output=True, text=True).stdout
print("\n".join(l for l in out.splitlines() if "Requests/sec" in l or "Average" in l))
srv.kill()
EOF
done 2>&1 | tee -a bench-axum.txt
```

Then two checks on `newconn` and `echo`. With oha on 2 CPUs, oha is what
limits these two scenarios: it is 98% busy while the server isn't. Their
p99 then measures how long oha's threads wait for a CPU (16–20 ms), not
the server. The first loop compares `--defer-accept` with the default (a
small wrapper passes the option, since `bench.py` starts the server
itself). The second gives oha 4 CPUs:

```sh
printf '#!/bin/sh\nexec "%s/server" --defer-accept "$@"\n' "$PWD" > server-defer
chmod +x server-defer
for round in 1 2 3; do
  for build in ./server ./server-defer; do
    echo "== round $round: $build"
    python3 bench.py --oha ./oha --server "$build" --only newconn
  done
done 2>&1 | tee -a bench-axum.txt
for round in 1 2; do
  for build in ./server bench/axum/target/release/cerveur-axum-bench ./server-defer; do
    echo "== round $round, oha on 4 CPUs: $build"
    python3 bench.py --oha ./oha --server "$build" --only newconn,echo --client-cpus 2,3,6,7
  done
done 2>&1 | tee -a bench-axum.txt
```

About 6 minutes. On a 4-core, 8-thread CPU, CPUs 6 and 7 are usually the
second threads of cores 2 and 3. Check with `lscpu -e`: none of oha's
CPUs may share a core with CPU 0 or 1, where the server runs.

Send `bench-axum.txt` back as in step 10.

The server pinning (`--server-cpus`) applies to both servers the same way;
Axum's worker threads are set to the same count as cerveur's reactors (2).
