# Working on cerveur

A multi-core HTTP/1.1 server in C. `server.c` is a unity build: it includes
the files in `src/` in order, and they are never compiled on their own.
`server.h` is the public API. The current work is planned in
`docs/PLAN_0.6.md` (checkboxes, ticked as items are done, with a note where
the result differs from the plan); later work is in `docs/ROADMAP.md`.

## Build and test

```sh
deploy/fetch_deps.sh                       # stc/ and llhttp/, pinned
LLHTTP="llhttp/src/api.c llhttp/src/http.c llhttp/src/llhttp.c"
gcc -std=gnu11 -O2 -g -Wall -Wextra -Wno-unused-parameter -Wno-sign-compare -Werror \
    -pthread -Illhttp/include -o server server.c $LLHTTP          # Windows: add -lws2_32
deploy/run_tests.sh ./server               # the Python suites (needs `websockets`)
```

- C unit tests: build `server.c` with `-DSERVER_NO_MAIN -c`, then link
  `tests/test_unit.c` against it (see the `linux` job in
  `.github/workflows/ci.yml`). Also with `-O0 -g -DHTTP_DEBUG`.
- Fuzz targets (`fuzz/fuzz_*.c`): `-DFUZZ_STANDALONE` for the built-in
  driver (`FUZZ_SECONDS=30 ./fuzz_http`), or clang with libFuzzer.
- The CI workflow is the reference for every build and test command.

## Rules

- **Performance gate.** `bench/gate.py` counts instructions and system
  calls per request under callgrind (CI job "Performance gate") against
  `bench/reference.json`, and fails above +3% instructions. A change that
  costs more on purpose updates the reference in the same commit and says
  why. On failure, CI prints per-function profiles here and at
  `bench/reference.commit`: read them before guessing. The gate measures the
  demo server (`src/demo.c`), so a fast path must be decided per request,
  not globally.
- **Measure, then change.** Timings on a laptop or a shared CI runner are
  noisy; instruction and system-call counts are exact. Throughput numbers
  come from `bench.py`, alternating builds over several rounds.
- **Untrusted input.** Every new parser gets limits, a fuzz target (or a
  check in an existing one), and tests of hostile input.
- **Every feature** is documented (README or the guides in `docs/guides/`,
  and `CHANGELOG.md`), and tested in CI on Linux and Windows, with
  `http_test_*` where it can be.
- **`docs/api/` is generated** from `server.h`: after changing the header,
  run `python3 docs/gen_api.py` (CI runs it with `--check`).
- **Both platforms.** Linux (epoll) and Windows (IOCP, MinGW-w64) share the
  code; platform code stays behind the existing `#ifdef _WIN32`. Windows is
  tested by CI on every push.
- **Memory per connection** is measured by the CI job `memory`
  (`bench/memory.py`, resident memory): pages never written don't count, so
  shrinking a buffer that was never filled saves nothing.

## Git and GitHub

- Work on a branch and push it to run CI; read results with `gh`. Never
  push to `main`, merge, tag or release unless the maintainer asks for that
  specific release.
- The release workflow checks that the tag matches the version in
  `CMakeLists.txt` (also in `meson.build`).
- Never dismiss code-scanning (CodeQL) alerts: fix the cause, or leave the
  decision to the maintainer.
- Commits and pull requests carry the attribution lines Claude Code asks
  for.
- Don't kill processes broadly (e.g. every `python`): other projects may run
  on the same machine. Kill the server by name or PID only.
