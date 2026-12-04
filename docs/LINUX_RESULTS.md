# Linux results

Results of running [LINUX.md](LINUX.md), steps 1 to 8, on a Linux machine.
Step 9 (the benchmark) has **not** been run yet; see [below](#9-the-linux-benchmark--not-run).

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
| 9. Linux benchmark | ⏸ not run: the oha binary was not allowed to run (see below) |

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

## 9. The Linux benchmark: not run

Nothing was measured. The `oha` release binary
(`oha-linux-amd64`, latest release, SHA-256
`85c6eb98066b8c8bd513b2dd96fafd8f9863249ea653606bae1ca2e3a75c43d2`) was
downloaded. The agent's permission policy then blocked running it, because
it is an unvetted binary from the internet. So `bench/baseline-linux.json`,
`bench-linux.txt` and `bench-alternating.txt` don't exist yet.

This machine is also not a good place for the benchmark numbers:

- It is a laptop with the `powersave` CPU governor, and that can't be changed
  without `sudo` (`cpupower frequency-set -g performance`).
- Other programs were running (an editor and a browser), with a load average
  of about 2.
- It has 4 physical cores. Pinning the server to CPUs 0 and 1 and oha to CPUs
  2 and 3 keeps them on separate physical cores (the SMT siblings are 0/4,
  1/5, and so on), but only just.

To finish step 9, run it on an idle machine where oha may run, preferably a
dedicated one with the `performance` governor. Then commit
`bench/baseline-linux.json` and add the tables to the README and
`docs/PLAN.md`.
