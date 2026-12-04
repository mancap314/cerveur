# Linux results

Results of running every step of [LINUX.md](LINUX.md) on a Linux machine.
Steps 1 to 8 ran on 2026-12-04 and step 9 (the benchmark) right after them.
The benchmark ran on a laptop, not a dedicated machine, so its numbers are
indicative only (see [step 9](#9-the-linux-benchmark)).

| | |
|---|---|
| Date | 2026-12-04 |
| Commit | `19bf55c` (branch `production-readiness`) |
| OS | Debian 12 (bookworm), kernel 6.1.0-40-amd64, x86_64, bare metal |
| CPU | Intel Core i5-10300H (4 cores / 8 threads, max 2.5 GHz), 15 GiB RAM |
| Compilers | gcc 12.2.0, clang 14.0.6 |
| Python | 3.11.2, `websockets` 17.4 (in `.venv`) |
| Dependencies | STC 581b925fbe, llhttp release/v9.4.3 (from `deploy/fetch_deps.sh`) |

## Summary

| Step | Result |
|---|---|
| 4. Build (`-Werror`), library, C++ example | ✅ no warnings |
| 5. Test suites | ✅ 175 passed, 0 failed, exit status 0 |
| 6. ASan + UBSan | ✅ 175 passed, 0 failed, no sanitizer reports |
| 6. TSan | ✅ 174 passed, 0 failed, no sanitizer reports (1 check skipped on purpose) |
| 7. Behind nginx, Caddy, HAProxy | ✅ 45 passed, 0 failed |
| 8. Performance gate | ✅ instructions 1 to 4% below the reference, syscalls equal |
| 9. Linux benchmark | ✅ `errors=0` everywhere. Against 0.1.0: same throughput within noise, except echo at −2.5% |

## Deviations from LINUX.md

- **No root access.** This machine has no passwordless `sudo`, so nothing was
  installed with `apt-get install`. gcc, clang, valgrind, openssl and
  Python were already installed.
- **nginx and HAProxy** came from Debian's own packages (`nginx` 1.22.1-9+deb12u12,
  `haproxy` 2.6.12-1+deb12u4), downloaded with `apt-get download` and unpacked
  with `dpkg -x` into a local folder instead of being installed. HAProxy also
  needed `libopentracing-c-wrapper0` and `libopentracing1`, unpacked the same
  way. Caddy v2.8.4 is the release archive given in step 7.
- **nginx temp paths.** Without the system install, nginx's built-in
  `/var/lib/nginx/body` doesn't exist. A small wrapper added
  `client_body_temp_path` and `proxy_temp_path` (and the fastcgi/uwsgi/scgi
  ones) to the generated `/tmp/stack/nginx.conf`, pointing to a user-writable
  folder. `nginx.conf` and `deploy/start_test_stack.sh` were not changed.
- **Step 7 ran without `sudo`.** All its ports are above 1024, so
  `deploy/start_test_stack.sh` works as a normal user.
- **Shell.** The `$LLHTTP` variable in steps 4, 6 and 8 relies on word
  splitting. That works in bash and sh but not in zsh, where gcc reads the
  three paths as one file name (`fatal error: llhttp/src/api.c llhttp/src/http.c llhttp/src/llhttp.c: No such file or directory`).
  The commands were run under `bash`. LINUX.md could say to use bash, or use
  `$=LLHTTP` in zsh.
- **Step 9 kept the `powersave` CPU governor**, because changing it needs
  `sudo`. oha came from the step 9 URL and was run from a temporary folder,
  not from `./oha`. The 0.1.0 worktree also went to a temporary folder
  instead of `/tmp/cerveur-0.1`.
- **Debian 12 instead of Ubuntu 24.04**, so gcc 12 instead of 13. This
  matters only for the gate (step 8).

## 4. Build

```
bind = 0.0.0.0
port = 8080
threads = 0 (one per CPU: 8)
```

The server and library builds gave no warnings under `-Werror`. The C++
example (`example.cpp`, g++ 12, `-std=c++17 -Wall`) built with no output.

## 5. Test suites

`deploy/run_tests.sh ./server`, exit status 0:

| Suite | Result |
|---|---|
| test_http.py | 33 passed, 0 failed |
| test_ws.py | 35 passed, 0 failed |
| test_ps.py | 14 passed, 0 failed |
| test_config.py | 18 passed, 0 failed |
| test_limits.py | 26 passed, 0 failed |
| test_hooks.py | 26 passed, 0 failed |
| test_observability.py | 23 passed, 0 failed |

The Linux-only checks passed:

```
out of file descriptors (Linux)
  PASS at the descriptor limit the server doesn't spin (CPU < 0.3 s in 2 s)
  PASS ... and serves again once descriptors are free
log rotation (SIGHUP)
  PASS SIGHUP reopens the log files
```

The two timing checks in `test_ws.py` passed on the first run. No re-run was needed.

## 6. Sanitizers

Built with clang 14 as in LINUX.md. Both runs exited with status 0, and
`grep -E "Sanitizer|runtime error" test-asan.txt test-tsan.txt` found
nothing.

| Suite | ASan + UBSan | TSan |
|---|---|---|
| test_http.py | 33 / 0 | 33 / 0 |
| test_ws.py | 35 / 0 | 35 / 0 |
| test_ps.py | 14 / 0 | 14 / 0 |
| test_config.py | 18 / 0 | 18 / 0 |
| test_limits.py | 26 / 0 | 26 / 0 |
| test_hooks.py | 26 / 0 | 26 / 0 |
| test_observability.py | 23 / 0 | 22 / 0 |

(passed / failed)

The one check missing under TSan is "SIGHUP reopens the log files".
`test_observability.py` skips it on purpose when `TSAN_OPTIONS` is set,
because ThreadSanitizer intercepts `sigwait`. The timing checks also passed
under TSan.

## 7. Behind nginx, Caddy and HAProxy

nginx 1.22.1, Caddy v2.8.4 and HAProxy 2.6.12. All six ports (8080 to 8082
and 8443 to 8445) came up. `python3 test_proxy.py`, exit status 0:

```
45 passed, 0 failed
```

Every section passed: X-Forwarded-For/-Proto, the PROXY protocol,
keep-alive and header timeouts, WebSocket pings, backlog against liveness,
SSE keepalives, through nginx, Caddy and HAProxy with PROXY v2 (all over
TLS), and the upstream keep-alive pool. The stack was stopped afterwards.

## 8. Performance gate

`python3 bench/gate.py --server ./server --iostats-server ./server_io`, exit status 0:

```
  keepalive.instructions        3,666.1   reference 3,836.2  -4.4%
  keepalive.syscalls              3.004   reference 3.004  +0.000
  newconn.instructions          7,519.0   reference 7,619.4  -1.3%
  newconn.syscalls                6.003   reference 6.003  +0.000
```

The system call counts match the reference exactly. Instruction counts are
1.3% and 4.4% below it. The reference was recorded with Ubuntu 24.04's gcc
13, and this run used gcc 12, so the gap comes from the compiler, as LINUX.md
predicts. It is not a regression.

## 9. The Linux benchmark

oha 1.17.0 (`oha-linux-amd64`, SHA-256
`85c6eb98066b8c8bd513b2dd96fafd8f9863249ea653606bae1ca2e3a75c43d2`). The
server was built with `gcc -O2` as in LINUX.md and pinned to CPUs 0 and 1,
with oha on CPUs 2 and 3. Those are separate physical cores (their SMT
siblings are CPUs 4 to 7). Each line is the median of 3 runs of 5 s.

**Read these numbers with care.** The machine is a laptop with the
`powersave` governor (no `sudo` to change it), and an editor and a browser
were open. Comparing builds within one session is fair. Absolute numbers
from this machine are not representative of a dedicated server.

### Baseline (`bench/baseline-linux.json`)

```
server: ./server on CPUs [0, 1] (2 reactors), client on CPUs [2, 3], 3 x 5s runs, median shown
  hello    rps=194,928  p50_ms=0.17  p99_ms=4.17  mbps=5.26  errors=0  cpu_user_us=1.78  cpu_kern_us=5.69  cpu_util=0.68
  newconn  rps=31,476  p50_ms=0.49  p99_ms=17.66  mbps=0.85  errors=0  cpu_user_us=5.46  cpu_kern_us=24.52  cpu_util=0.47
  stream   rps=14,943  p50_ms=1.18  p99_ms=2.79  mbps=282.26  errors=0  cpu_user_us=126.16  cpu_kern_us=8.29  cpu_util=0.98
  echo     rps=40,920  p50_ms=0.23  p99_ms=3.39  mbps=2681.55  errors=0  cpu_user_us=8.55  cpu_kern_us=37.05  cpu_util=0.90
  sse-gap  gap_p50_ms=10.25  gap_p99_ms=11.06  gap_max_ms=11.39  cpu_user_us=1000.00  cpu_kern_us=2500.00  cpu_util=0.03
```

The load average went from 0.2 to 3.9 during this run. Its numbers are 3 to
6% below the same build in the alternating run below, and hello's p99 of
4.17 ms is noise: it measured 0.33 to 0.36 ms in the alternating run. The
alternating run is the better measure of this build.

### Against 0.1.0 (alternating, 3 rounds)

Each cell is the median of the three rounds. The full output is in
`bench-alternating.txt`.

| Scenario | rps, this branch | rps, 0.1.0 (`ed69156`) | Change | CPU µs/req, this branch | CPU µs/req, 0.1.0 | Change |
|---|---|---|---|---|---|---|
| hello | 202,040 | 202,672 | −0.3% | 7.29 | 7.56 | −3.6% |
| newconn | 32,686 | 32,547 | +0.4% | 28.82 | 28.31 | +1.8% |
| stream | 15,482 | 15,493 | −0.1% | 129.22 | 128.79 | +0.3% |
| echo | 43,498 | 44,608 | −2.5% | 42.54 | 42.72 | −0.4% |

(CPU µs/req = median `cpu_user_us` + median `cpu_kern_us`. All runs had
`errors=0`.)

Per round, in rps (this branch / 0.1.0):

| Scenario | Round 1 | Round 2 | Round 3 |
|---|---|---|---|
| hello | 202,040 / 203,091 | 200,076 / 199,986 | 202,988 / 202,672 |
| newconn | 32,686 / 32,547 | 32,508 / 32,437 | 32,704 / 32,582 |
| stream | 15,473 / 15,493 | 15,482 / 15,489 | 15,503 / 15,574 |
| echo | 43,421 / 44,810 | 43,818 / 44,608 | 43,498 / 44,451 |

What this shows:

- **hello, newconn, stream:** no measurable throughput change. The round-to-round
  spread (about 1.5%) is larger than the gaps. hello uses 3.6% less CPU per
  request, almost all of it user time (1.78 against 2.13 µs). This matches
  the lower instruction count in the gate (step 8).
- **echo is the one consistent gap.** This branch was slower in all three
  rounds, by 1.8% to 3.1%, with the same CPU per request (42.5 against
  42.7 µs). Its server CPU use was also a little lower (`cpu_util` 0.90 to
  0.92 against 0.93 to 0.95). So the server isn't working harder per request;
  it is a little less busy, and the cause is waiting rather than computing.
  The gap is small, and the machine is noisy, so it should be checked on a
  dedicated machine before anyone acts on it.
- **Tail latency** (p99) is the same for both builds within noise. newconn's
  p99 of 17 to 20 ms comes from connection setup on this machine, and both
  builds show it.
