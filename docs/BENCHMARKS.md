# Benchmarks

[README](../README.md) · [Guides](guides/README.md)

Measured with `bench.py` on a laptop: Intel Core i3-1115G4 (2 cores,
4 threads), Windows 11, over loopback. The server ran with 2 reactor threads
pinned to CPUs 0–1, and the load generator ([oha](https://github.com/hatoo/oha))
on CPUs 2–3. Medians of 5 runs of 4 s, with other programs using about half of
the machine at the time.

| Scenario | Requests/s | Latency p50 / p99 | Server CPU per request | Server CPU busy |
|---|---|---|---|---|
| `GET /`, 64 keep-alive connections | 83,700 | 0.58 / 4.6 ms | 12 µs | 45% |
| `GET /`, 32 connections, a new TCP connection per request | 5,400 | 5.0 / 28 ms | 81 µs | 20% |
| `GET /stream?n=2000` (2000 formatted lines, ~19 KB), 16 connections | 11,600 (219 MB/s) | 1.1 / 6.1 ms | 134 µs | 74% |
| `POST /echo` with 64 KB bodies, 16 connections | 21,300 (1.4 GB/s) | 0.55 / 4.5 ms | 63 µs | 66% |

In the first two scenarios the server's cores were less than half busy: the
load generator on the other two cores was the limit, so the server's own
ceiling there is higher than these figures. Server-sent events scheduled every
10 ms arrive every ~16 ms on Windows, which is the system timer's resolution.

**Caveats.** One laptop, loopback only, and a real network changes the cost
of sending. Run-to-run noise on this machine reached 10–30%, so compare
builds by alternating them and looking at paired differences rather than
single runs.

**On Linux.** `bench.py` on another laptop: Intel Core i5-10300H, Debian 12,
gcc 12, `performance` CPU governor; the server on 2 physical cores, oha on 2
others; medians of 3 runs of 5 s (`bench/baseline-linux.json`; details in
[docs/LINUX_RESULTS.md](LINUX_RESULTS.md)):

| Scenario | Requests/s | Latency p50 / p99 | Server CPU per request | Server CPU busy |
|---|---|---|---|---|
| `GET /`, 64 keep-alive connections | 202,800 | 0.17 / 0.31 ms | 7.3 µs | 68% |
| `GET /`, 32 connections, a new TCP connection per request | 32,600 | 0.48 / 20.5 ms | 28.6 µs | 46% |
| `GET /stream?n=2000`, 16 connections | 15,500 (293 MB/s) | 1.0 / 2.1 ms | 129 µs | 99% |
| `POST /echo` with 64 KB bodies, 16 connections | 44,300 (2.9 GB/s) | 0.20 / 2.1 ms | 42.6 µs | 93% |

Run-to-run noise there was about 1%, much lower than on the Windows laptop.
These figures predate the stream and echo work, which raised `stream` to
about 24,000 and `echo` to about 54,000 requests per second (below).

**Compared with Axum.** On the same Linux laptop, against a minimal
[Axum](https://github.com/tokio-rs/axum) 0.8 server (`bench/axum`: Tokio
1.54, 2 worker threads, the same endpoints), `powersave` governor. Each server had
2 threads pinned to CPUs 0–1 and oha ran on CPUs 2–3; the two servers took
turns over three rounds, and the table shows medians. The runs were on
2026-12-05 at commit `3ec61c5`, and `stream` again after the formatter
change (`2b75455`). Details and every round:
[docs/LINUX_RESULTS.md](LINUX_RESULTS.md).

| Scenario | Requests/s, cerveur | Requests/s, Axum | Server CPU per request, cerveur | Server CPU per request, Axum |
|---|---|---|---|---|
| Keep-alive `GET /` | 200,610 | 178,947 (−11%) | 7.3 µs | 11.1 µs (+52%) |
| New connection per request (oha on 4 CPUs) | 42,800–42,900 | 40,300–40,900 (−5%) | 28.3 µs | 42.7 µs (+51%) |
| 64 KB echo | 53,942 | 55,030 (+2%) | 33.2 µs | 35.7 µs (+7%) |
| 2000-line stream | 23,875 | 19,242 (−19%) | 83.3 µs | 103.4 µs (+24%) |

cerveur uses a third less CPU than Axum per small request and per new
connection, and serves more of them per second. On `echo`, oha on two CPUs is
the limit for both servers: with oha on four CPUs, cerveur handles 9–12%
more requests per second than Axum. On new connections, oha on two CPUs was
the limit too (both servers near 33,000 requests/s), hence the four-CPU row.
When Axum streams the 2000 lines as one chunk per line rather than building
the body in one buffer, it handles about a tenth of cerveur's requests
(1,220 against 13,930 per second, measured before the stream work, at
`f385b70`). Axum does far more (HTTP/2, TLS, middleware), so this compares
the core HTTP/1.1 path only. These numbers predate the last 0.2.0 changes,
which don't affect default requests (instruction counts: −0.7%).

**Since 0.1.0.** The limits, hooks, logging and metrics added in 0.2 were
measured two ways. Counting instructions under callgrind on Linux (CI's
performance gate, every feature at its default), a keep-alive `GET /`
costs 3,836 instructions against 5,547 in 0.1.0 (−31%), and a request on a
new connection 7,619 against 9,283 (−18%): writing response heads without
the printf-like formatter more than paid for the new features. On this
Windows laptop, four rounds alternating 0.1.0 and 0.2 builds on the
`hello`, `stream` and `echo` scenarios showed no difference beyond the
noise in either direction. On Linux, three alternating rounds put
throughput and CPU per request within 1.5% of 0.1.0 in every scenario,
with mixed signs between rounds: the new features cost nothing measurable.

**Routing.** A route is found through a tree on path segments, built at
startup, rather than by trying every route in order (as up to 0.4).
`bench/router.c` times both on tables like a REST API (`GET /resN` and
`GET /resN/:id`, every route asked for in turn, plus one path in ten that
matches nothing), best of 5, in nanoseconds per request:

| Routes | Index, Windows laptop | Table walk, Windows laptop | Index, Linux (CI) | Table walk, Linux (CI) |
|---|---|---|---|---|
| 10 | 35 | 53 | 17 | 32 |
| 100 | 43 | 378 | 29 | 232 |
| 1,000 | 64 | 3,502 | 38 | 2,200 |

The Windows laptop is the one above; Linux is a GitHub Actions runner (the
performance gate's job prints it on every push). A route without parameters
that nothing earlier in the table could match is found by its whole path in
a hash table, so `GET /` costs what it did before. The gate also counts
instructions for a request to the last of 100 extra routes in the demo
(`routes`), next to `GET /` (`keepalive`).

**Running the benchmark yourself:**

    python bench.py --oha path/to/oha --save before.json
    python bench.py --oha path/to/oha --compare before.json
    python bench.py --server path/to/other/server --only hello,echo

**Checking a change for performance regressions.** Timings on a laptop or a
shared CI runner are too noisy to catch a few percent, so CI counts work
instead: `bench/gate.py` (Linux, needs valgrind) measures the server's
instructions per request under callgrind and its system calls per request
with an `-DIO_STATS` build, for keep-alive requests and for a new connection
per request, and fails if instructions grow by more than 3% or system calls
by more than 0.05 per request over `bench/reference.json`:

    gcc -std=gnu11 -O2 -g -pthread -Illhttp/include -o server server.c $LLHTTP
    gcc -std=gnu11 -O2 -pthread -Illhttp/include -DIO_STATS -o server_io server.c $LLHTTP
    python3 bench/gate.py --server ./server --iostats-server ./server_io
    python3 bench/gate.py --server ./server --iostats-server ./server_io --update   # new reference

The reference depends on the compiler, so it is recorded with CI's gcc
(Ubuntu 24.04). A change that costs more on purpose updates it in the same
commit, with the reason. For throughput and latency, compare `bench.py` runs
(`bench/baseline-windows.json` is this laptop's baseline) by alternating the
builds, as described above.

`bench.py` pins the server and oha to separate CPUs (`--server-cpus`,
`--client-cpus`) and reports throughput, latency, the server's CPU time per
request (user and kernel) and how busy its cores were. Any server that takes
`--bind=ADDR port threads` and serves the same endpoints can be measured; with
a `-DIO_STATS` build it also shows system calls per request.
