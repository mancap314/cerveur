# Linux results

Results of running every step of [LINUX.md](LINUX.md) on a Linux machine.
Steps 1 to 8 ran on 2026-12-04. Step 9 (the benchmark) ran on 2026-12-05
with the `performance` CPU governor. Step 11 (the comparison with Axum) ran
on 2026-12-05 too, with the `powersave` governor. Both ran on a laptop, not
a dedicated machine (see [step 9](#9-the-linux-benchmark)).

| | |
|---|---|
| Date | 2026-12-04 (steps 1 to 8), 2026-12-05 (steps 9 and 11) |
| Commit | `19bf55c` (steps 1 to 9), `f385b70` (step 11), branch `production-readiness` |
| OS | Debian 12 (bookworm), kernel 6.1.0-40-amd64, x86_64, bare metal |
| CPU | Intel Core i5-10300H (4 cores / 8 threads, max 2.5 GHz), 15 GiB RAM |
| Compilers | gcc 12.2.0, clang 14.0.6 |
| Python | 3.11.2, `websockets` 17.4 (in `.venv`) |
| Rust (step 11) | rustc 1.97.1; axum 0.8.9, tokio 1.54.1, hyper 1.13.0 (from `bench/axum/Cargo.lock`) |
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
| 9. Linux benchmark | ✅ `errors=0` everywhere. Against 0.1.0: same throughput and CPU per request, within 1.5% |
| 11. Against Axum | ✅ `errors=0` everywhere. cerveur is ahead on hello and newconn and behind on stream (−24%) and echo (−20%); new items in docs/PLAN.md |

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
- **Step 9's governor was set to `performance` by the user**, with `sudo`,
  before the second run. oha came from the step 9 URL and was run from a
  temporary folder, not from `./oha`. The 0.1.0 worktree also went to a temporary folder
  instead of `/tmp/cerveur-0.1`.
- **Step 11 ran with the `powersave` governor.** The governor had gone back
  to `powersave` by then, and setting it needs `sudo`. The three rounds agree
  within 3%, so the comparison holds. Rust was already installed (no
  `rustup` step), oha was downloaded again into `./oha` (same SHA-256 as in
  step 9), and the build line was run under zsh with the three llhttp files
  spelled out (see "Shell" above).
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

The results below come from the second run, on 2026-12-05, with the
`performance` governor on all 8 CPUs (driver `intel_pstate`). The first run,
on 2026-12-04, used `powersave`; it is summarized
[at the end](#first-run-with-the-powersave-governor).

The machine is a laptop, with an editor and a browser open, so take
absolute numbers as indicative of this machine only. Comparisons between
builds within one session are fair. The load average went up to about 4
during the runs: that is the benchmark itself (2 server threads and 2 oha
threads), not other programs.

### Baseline (`bench/baseline-linux.json`)

```
server: ./server on CPUs [0, 1] (2 reactors), client on CPUs [2, 3], 3 x 5s runs, median shown
  hello    rps=202,755  p50_ms=0.17  p99_ms=0.31  mbps=5.47  errors=0  cpu_user_us=1.72  cpu_kern_us=5.55  cpu_util=0.68
  newconn  rps=32,561  p50_ms=0.48  p99_ms=20.51  mbps=0.88  errors=0  cpu_user_us=5.46  cpu_kern_us=23.15  cpu_util=0.46
  stream   rps=15,518  p50_ms=1.02  p99_ms=2.06  mbps=293.12  errors=0  cpu_user_us=123.05  cpu_kern_us=5.80  cpu_util=0.99
  echo     rps=44,328  p50_ms=0.20  p99_ms=2.09  mbps=2904.84  errors=0  cpu_user_us=7.85  cpu_kern_us=34.70  cpu_util=0.93
  sse-gap  gap_p50_ms=10.24  gap_p99_ms=10.63  gap_max_ms=10.94  cpu_user_us=500.00  cpu_kern_us=1000.00  cpu_util=0.01
```

These numbers agree with the same build in the alternating run below, within
1%.

### Against 0.1.0 (alternating, 3 rounds)

Each cell is the median of the three rounds. The full output is in
`bench-alternating.txt`.

| Scenario | rps, this branch | rps, 0.1.0 (`ed69156`) | Change | CPU µs/req, this branch | CPU µs/req, 0.1.0 | Change |
|---|---|---|---|---|---|---|
| hello | 203,051 | 201,611 | +0.7% | 7.29 | 7.34 | −0.7% |
| newconn | 32,611 | 32,580 | +0.1% | 28.79 | 28.38 | +1.4% |
| stream | 15,495 | 15,542 | −0.3% | 129.06 | 129.09 | 0.0% |
| echo | 44,459 | 44,662 | −0.5% | 42.60 | 42.49 | +0.3% |

(CPU µs/req = median `cpu_user_us` + median `cpu_kern_us`. All runs had
`errors=0`.)

Throughput change per round (this branch against 0.1.0):

| Scenario | Round 1 | Round 2 | Round 3 |
|---|---|---|---|
| hello | +0.1% | +1.1% | +0.7% |
| newconn | −0.1% | +0.5% | −0.3% |
| stream | −0.2% | −0.5% | −0.5% |
| echo | +0.4% | −1.0% | −0.4% |

What this shows:

- **Throughput is the same as 0.1.0** in all four scenarios. Every
  difference is within 1%, and for newconn and echo the rounds don't even
  agree on the sign.
- **CPU per request is also the same**, within 1.5%. hello's user time is
  still lower on this branch (1.82 against 1.97 µs), in line with the lower
  instruction count from the gate (step 8). Here, though, a little more
  kernel time offsets it.
- **Tail latency** (p99) shows no difference between the builds beyond
  run-to-run noise. newconn's p99 of 17 to 20 ms comes from connection setup
  on this machine, and both builds show it.

### First run, with the powersave governor

Same machine and builds, but with the `powersave` governor. Outputs:
`bench-linux-powersave.txt` and `bench-alternating-powersave.txt`.

| Scenario | rps, this branch | rps, 0.1.0 | Change | CPU µs/req change |
|---|---|---|---|---|
| hello | 202,040 | 202,672 | −0.3% | −3.6% |
| newconn | 32,686 | 32,547 | +0.4% | +1.8% |
| stream | 15,482 | 15,493 | −0.1% | +0.3% |
| echo | 43,498 | 44,608 | −2.5% | −0.4% |

In that run echo was 1.8% to 3.1% slower in every round, with the same CPU
per request. With the `performance` governor this gap is gone (−0.5%, mixed
signs between rounds). The likely cause is frequency scaling, not the code.
The first baseline (`powersave`) was also 3 to 8% below this one.

## 11. The comparison with Axum

Run on 2026-12-05 at commit `f385b70`, with the `powersave` governor (see
the deviations above). `cargo build --release` gave `Finished release`, and
the server answered `Hello from STC coroutines!`. Both servers ran with 2
threads (2 reactors for cerveur, 2 Tokio workers for Axum), on CPUs 0 and 1,
with oha on CPUs 2 and 3. They took turns for three rounds, each round
3 runs of 5 s. All runs had `errors=0`. The full output is in
`bench-axum.txt`.

### Throughput and CPU per request

Each cell is the median of the three rounds. CPU µs/req is the median
`cpu_user_us` plus the median `cpu_kern_us`.

| Scenario | rps, cerveur | rps, Axum | Axum vs cerveur | CPU µs/req, cerveur | CPU µs/req, Axum | Axum vs cerveur |
|---|---|---|---|---|---|---|
| hello | 202,390 | 181,118 | −10.5% | 7.49 | 11.09 | +48% |
| newconn | 32,546 | 32,848 | +0.9% | 28.76 | 45.25 | +57% |
| stream | 15,394 | 20,137 | +30.8% | 129.84 | 99.20 | −24% |
| echo | 44,095 | 55,117 | +25.0% | 43.05 | 35.88 | −17% |

Axum's throughput against cerveur's, per round:

| Scenario | Round 1 | Round 2 | Round 3 |
|---|---|---|---|
| hello | −10.4% | −13.0% | −10.4% |
| newconn | −0.9% | +1.2% | +0.8% |
| stream | +30.8% | +30.8% | +30.6% |
| echo | +24.6% | +23.6% | +27.4% |

Latencies (range over the three rounds):

| Scenario | p50 ms, cerveur | p50 ms, Axum | p99 ms, cerveur | p99 ms, Axum |
|---|---|---|---|---|
| hello | 0.17 | 0.33–0.35 | 0.31–0.40 | 0.60–0.62 |
| newconn | 0.48 | 0.48 | 20.46–20.51 | 16.66–16.90 |
| stream | 1.03–1.16 | 0.79 | 2.07–2.33 | 1.23–1.27 |
| echo | 0.20–0.24 | 0.16–0.26 | 3.08–3.80 | 0.49–0.59 |

Split of the CPU time (medians, µs per request, user / kernel):

| Scenario | cerveur | Axum |
|---|---|---|
| hello | 1.97 / 5.52 | 4.95 / 6.14 |
| newconn | 5.53 / 23.23 | 18.84 / 26.41 |
| stream | 122.18 / 7.66 | 89.38 / 9.82 |
| echo | 8.21 / 34.84 | 8.84 / 27.04 |

cerveur's numbers agree with the step 9 baseline (taken with the
`performance` governor) within 1%.

### One chunk per line

The second command of step 11: cerveur's `/stream?n=2000` against Axum's
`/stream-items?n=2000`, where Axum sends one chunk per line. 16
connections, 5 s, no CPU pinning.

| Server | Requests/sec | Average latency |
|---|---|---|
| cerveur | 13,930 | 1.14 ms |
| Axum | 1,220 | 13.11 ms |

Here cerveur is about 11 times faster.

### What this shows

- **hello and newconn:** cerveur handles 10–13% more requests per second
  on hello, with half the latency. On newconn both servers handle the same
  number. On both, cerveur uses a third less CPU per request, mostly user
  time (1.97 against 4.95 µs on hello, 5.53 against 18.84 µs on newconn).
- **stream:** Axum handles 31% more requests per second. The gap is in
  user time (122 against 89 µs per request), so it is in cerveur's own
  code, not the kernel.
- **echo:** Axum handles 25% more requests per second, with a p99 six
  times lower (about 0.5 ms against 3–3.8 ms). cerveur spends more time in
  the kernel (35 against 27 µs per request).
- **newconn tail:** cerveur's p99 is 20.5 ms against Axum's 16.7 ms.

### docs/PLAN.md updated

In Phase 0 of [PLAN.md](PLAN.md), the item "The same for the Axum
comparison server" is now checked, with the summary table. Three new open
items follow it: close the stream gap (profile the user time with callgrind
first), close the echo gap and fix its p99 (look at how the body is read and
written back), and look at the newconn p99 on the accept path.
