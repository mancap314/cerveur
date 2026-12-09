# Testing

[README](../README.md) · [Guides](guides/README.md)

For an application's own tests (requests through the real connection loop,
without sockets), see `http_test_*` in the [API reference](api/testing.md).
This page is about testing the server itself.

The test suites run against a running server (they need Python 3 and
`pip install websockets`, and exit with status 1 if a check fails):

    deploy/run_tests.sh ./server       # starts it, runs all nine suites, stops it

    ./server 8080 &                    # or by hand:
    python3 test_http.py 8080      # HTTP/1.1: routing, bodies, streaming, pipelining, limits (46 checks)
    python3 test_ws.py 8080        # WebSocket protocol, timers, idle timeouts (35 checks)
    python3 test_ps.py 8080        # pub/sub: rooms, fan-out, ordering, slow subscribers (14 checks)
    python3 test_config.py ./server    # settings, --config, reload, drain (starts its own servers)
    python3 test_limits.py ./server    # limits against abuse (starts its own servers)
    python3 test_hooks.py ./server     # hooks, route groups, built-in hooks (starts its own servers)
    python3 test_observability.py ./server   # logs, metrics, health checks (starts its own servers)
    python3 test_upgrade.py ./server   # Linux: --handoff and socket activation under load
    python3 test_smuggling.py 8080 # request smuggling: 36 malformed or ambiguous requests

`deploy/run_tests.sh` also fails if the server dies, if a sanitizer reports
anything, or (on Linux) if it doesn't shut down cleanly. On Windows, run it
from Git Bash with `PYTHON=python`.

The proxy tests use a build with shortened timers and real proxies (Linux):

    ./deploy/build_test_server.sh      # server_t with shortened timers
    ./deploy/start_test_stack.sh       # 3 servers + nginx, Caddy, HAProxy on 8443-8445
    python3 test_proxy.py              # 45 tests
    python3 test_smuggling.py --stack  # the smuggling cases through each proxy

On Windows, `deploy/build_test_server.sh` works from Git Bash, but
`start_test_stack.sh` is Linux-only; the proxy-independent parts of
`test_proxy.py` can be run against three `server_t` instances started by hand.

**Sanitizers.** Build with Clang and `-fsanitize=address,undefined` (or
`-fsanitize=thread`) and run `deploy/run_tests.sh` on the result.

**Fuzzing.** `fuzz/` has eleven targets for the code that handles untrusted input:
requests (`fuzz_http.c`: parser callbacks, router, bodies, query decoding,
`X-Forwarded-For`), WebSocket frames (`fuzz_ws.c`), PROXY protocol headers and
address parsing (`fuzz_proxy.c`), the formatter checked against the C
library's `vsnprintf` (`fuzz_fmt.c`), the per-address limits (`fuzz_limits.c`),
log escaping (`fuzz_log.c`), the request and response helpers (`fuzz_helpers.c`:
queries, forms, cookies, `Accept`, the JSON writer) and static files
(`fuzz_static.c`: the path check, `Range`, `If-None-Match`, dates), the HTTP
client's response parser and its url and header checks (`fuzz_client.c`) and
multipart bodies, fed whole and in pieces (`fuzz_multipart.c`), and the
router, checked against a plain walk through the table on random tables and
paths (`fuzz_router.c`). With Clang they build with libFuzzer:

    clang -g -O1 -fsanitize=fuzzer,address,undefined -Illhttp/include fuzz/fuzz_http.c \
        llhttp/src/api.c llhttp/src/http.c llhttp/src/llhttp.c -pthread -o fuzz_http
    ./fuzz_http -max_total_time=300 corpus/

With any other compiler, add `-DFUZZ_STANDALONE` (and `-lws2_32` on Windows)
for a simple built-in driver that mutates the targets' example inputs
(`FUZZ_SECONDS=60 ./fuzz_http`, or `./fuzz_http crash-file` to replay one).
`--write-seeds DIR` and `--write-dict FILE` give libFuzzer a starting corpus
and a dictionary.

**Continuous integration.** `.github/workflows/ci.yml` builds and tests on
Linux (gcc and clang, warnings as errors) and Linux ARM64 (with
ThreadSanitizer, and the suites under `--seccomp=client`), runs the suites under
AddressSanitizer + UndefinedBehaviorSanitizer, ThreadSanitizer and
MemorySanitizer, runs clang-tidy and the clang static analyzer, fuzzes each
target for a minute, runs the proxy and smuggling tests behind real nginx,
Caddy and HAProxy, tests the hardened build under `--seccomp`, `--user` and
the systemd unit (and the HTTP client under `--seccomp=client`), checks the CMake and Meson builds with a program built
against them, gates the instructions per request, and builds and tests on
Windows (MinGW-w64). `codeql.yml` runs CodeQL; `fuzz-nightly.yml` fuzzes each
target for an hour every night on a kept corpus and reports coverage;
`release.yml` builds, signs and publishes a tagged release.
