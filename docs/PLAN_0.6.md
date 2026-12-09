# Plan for 0.6: Linux performance

Roadmap items P1 and P5 ([ROADMAP.md](ROADMAP.md)), plus what 0.5 left
open and a container image (O2). 0.5 made cerveur usable for real
applications; 0.6 makes the platform most of them deploy on fast. Linux has
had almost no performance work: the Windows build was tuned first, and
Linux mostly inherited it. Features stay out of this release; TLS,
compression and more platforms stay in 0.7.

Items are listed in the order they are built. Rules for all of them:

- **Measure first.** Each change starts from a profile or a count that shows
  the problem, and ends with the numbers before and after. A change that
  doesn't measurably help is reverted, and the plan says so.
- **Two kinds of numbers.** Instructions and system calls per request
  (`bench/gate.py`, under callgrind in CI) are exact and are what CI checks.
  Throughput and latency need the Linux laptop (`bench.py`, alternating the
  builds over several rounds, as for the Axum comparison): GitHub's shared
  runners are too noisy for them. CI can't run those; they are run by hand
  and the results written in `docs/LINUX_RESULTS.md`.
- **Nothing breaks on Windows.** Linux-only code stays behind the
  platform's existing `#ifdef`s; the Windows build and its tests run on
  every push as before.
- **The gate stays green.** A change that costs instructions on purpose says
  why in its commit, as before.
- **Documented.** Every change visible to users goes in the changelog, and
  every new option in the README, the operations guide and the production
  checklist where it applies.

## 1. Where the time goes (P1)

- [ ] Profile with `perf` (cycles and system-call time, user and kernel) on
      the Linux laptop for the four `bench.py` scenarios: keep-alive
      `GET /`, a new connection per request, the 2000-line stream, and the
      64 KB echo. Write down the top functions in the server and in the
      kernel, and the system calls per request, in `docs/LINUX_RESULTS.md`.
- [ ] The same from callgrind in CI for the gate's scenarios, with the
      stream and echo scenarios counted too (today they are informational):
      decide whether they join the checked reference.
- [ ] Order the items below by what the profiles show. Items that the
      profiles show not to matter are dropped, with the reason.

## 2. Edge-triggered epoll (P1)

Today epoll is level-triggered, and a connection changes its interest
(`set_interest`: reading, writing or both) as it moves between reading a
request and flushing a response, which costs an `epoll_ctl` call each time.

- [ ] Count `epoll_ctl` calls per request in each scenario (an `-DIO_STATS`
      counter next to the others).
- [ ] Register connections once with `EPOLLIN | EPOLLOUT | EPOLLRDHUP |
      EPOLLET`, and track readiness in the connection (`ready`, `tx_full`
      already half do this): read until `EAGAIN`, write until `EAGAIN`, and
      wait for the next edge only then. No `epoll_ctl` after registration.
- [ ] The tricky cases, each with a test: a pipelined request left in the
      buffer after a response (no new edge will come), a handler that stops
      reading a body for backpressure, a connection migrated to another
      reactor (registered there with its readiness), the input buffer
      growing and shrinking, `--defer-accept`, and lingering close.
- [ ] Gate: system calls per request must go down in the keep-alive and
      stream scenarios; instructions must not go up beyond the noise.

## 3. Response head and body in one system call (P1)

A large body sent with `http_send_all()`, a static file piece, or an echo
is sent today with one `send()` for what is in the response buffer and
another for the external buffer, or copied into the response buffer first.

- [ ] `sendmsg` with two (or more) iovecs on Linux for the response buffer
      and the external buffer together, as the Windows code already does
      with `WSASend` and two buffers.
- [ ] Bodies above a threshold (to measure, likely 4–16 KB) passed to
      `http_send()` go out from the caller's memory when the socket can take
      them at once, instead of being copied into the response buffer; the
      copy stays for what the socket doesn't take. The awaited semantics of
      `http_send()` don't change.
- [ ] Gate: system calls per request in the echo and stream scenarios;
      throughput on the laptop for echo.

## 4. Static files without copying (P5)

Files are read on the worker pool into a buffer (up to 256 KB at a time)
and then sent from it.

- [ ] `sendfile` on Linux for files without a body transformation (all of
      them today: ranges included, precompressed variants included): the
      reactor sends from the open file, non-blocking, resuming on
      `EPOLLOUT`. The file is opened on the worker pool as now (opening can
      block); `sendfile` itself doesn't block on a page-cache hit, and a
      file not in the cache is read ahead on the pool first (`readahead` or
      a first `pread`) so the reactor never waits for the disk.
- [ ] `TransmitFile` on Windows, with the same rule: only from the
      completion port, never blocking the reactor.
- [ ] Under `--seccomp`: `sendfile` added to the allowed system calls, and
      the hardened CI job serves a file under the filter.
- [ ] `fuzz_static` and the static-file tests (traversal attempts, ranges,
      `304`, precompressed variants) pass unchanged; a test with a file
      larger than the socket buffers and a client that reads slowly.
- [ ] A `static` scenario in `bench.py` (a 1 MB file) and in the gate:
      CPU per request before and after.

## 5. Accepting connections (P1)

`--defer-accept` already exists, and the gate shows it lowers the cost of a
new connection by 11%.

- [ ] Count `accept4` calls and wake-ups per connection in the
      new-connection scenario: how many `accept4` calls return `EAGAIN`, and
      how many reactors wake for one connection.
- [ ] Accept in a loop up to a bound per wake-up (to keep fairness), and
      measure it against one per wake-up.
- [ ] Decide whether `--defer-accept` becomes the default on Linux (it
      changes when slow clients are counted against the header timeout:
      document it either way).
- [ ] `SO_INCOMING_CPU`, or a `SO_ATTACH_REUSEPORT_CBPF` program, so a
      connection lands on the reactor whose CPU receives its packets, only if
      the laptop shows a gain with the reactors pinned; otherwise dropped.

## 6. Zero-copy for large in-memory bodies (P5)

- [ ] `MSG_ZEROCOPY` for bodies above a threshold (the kernel documents a
      gain only above about 10 KB), with the completion notifications read
      from the error queue before the buffer may be reused. Measured on the
      laptop; kept only if it wins by a clear margin, otherwise documented
      as tried and dropped.

## 7. Leftovers from 0.5

- [ ] Room under the gate: once sections 2–5 have lowered the counts,
      record a new reference (`bench/gate.py --update`) in its own commit,
      with the numbers before and after, so the next features have room
      again (keep-alive was at +2.2% of the 3% allowed at 0.5.0).
- [ ] Memory per open stream (P6): an open WebSocket or event stream takes
      about 21 KB, mostly pages written for its request: the input buffer's
      first page, the context's zeroed part (3.5 KB, cleared on every
      request), and the first pages of the header space. Measure what
      clearing less of the context, or a smaller first piece of header
      space, saves with `bench/memory.py`; keep what saves at least 2 KB per
      stream without costing instructions.
- [ ] The "free the request context of a waiting stream" item (P6): close it
      in the roadmap with the 0.5 measurement as the reason, or keep it if
      the item above changes the picture.

## 8. A container image (O2)

- [ ] A `Dockerfile` (multi-stage: build with the release flags, run on a
      distroless or Alpine base as a non-root user), with the demo as the
      default command and the library and header in the image for building
      on top of it.
- [ ] Built and pushed by the release workflow to GitHub's container
      registry, for x86-64 and ARM64, signed and with a provenance
      attestation like the archives.
- [ ] Documented in the operations guide and the production checklist
      (file descriptor limits and `--bind` inside a container).

## Release

- [ ] The Linux laptop numbers for every scenario, before (0.5.0) and after,
      in `docs/LINUX_RESULTS.md` and the benchmarks page; the README's table
      updated.
- [ ] README, CHANGELOG, ROADMAP ticks; version 0.6.0; PR, tag, release.
