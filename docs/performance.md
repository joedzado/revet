# Performance

How to measure Revet, find where the time goes, and check that a change helped.

## Build the tools

```sh
cmake -S . -B build-perf -G Ninja -DCMAKE_BUILD_TYPE=Release -DBUILD_BENCHMARKS=ON
ninja -C build-perf revet_perf
```

`revet_perf` (`benchmarks/revet_perf.cpp`) runs about 75 microbenchmarks (escaping, JSON, routing, crypto,
gzip, HTML/SVG builders, SQLite) and 9 end-to-end HTTP benchmarks, and it profiles.

## Microbenchmarks: save, change, compare

```sh
build-perf/revet_perf save base                  # before the change
build-perf/revet_perf run base --name cand       # after: runs, saves "cand", prints the comparison
build-perf/revet_perf run base --filter db_      # one area only
build-perf/revet_perf compare base cand --min-delta 3
```

`Sig` is ✅/❌ only when the 95% intervals don't overlap *and* the change is at least `--min-delta`
percent (default 5). Run-to-run drift on a machine that also serves things is often 5–10%, so treat
smaller deltas as noise unless repeated runs agree.

## End-to-end HTTP

`e2e_*` benchmarks and `load` start a real `web::listen()` server in a child process and drive it over
loopback with a C++ keep-alive client. Two route sets share the same handlers:

| Route | What it measures |
|---|---|
| `/bare/plain` | framework floor: parse, route, dispatch, serialize, send |
| `/app/plain`, `/app/params`, `/app/json`, `/app/page`, POST `/app/form` | the same with `security::middleware` + `csrf::middleware`, like the app template |
| `/app/page` | `html_doc` + `standard_head` + a 50-row table, about 9 KB, gzip when asked |

```sh
build-perf/revet_perf run base --filter e2e                    # single-connection round trips
build-perf/revet_perf load --path /app/page --conns 8 --seconds 5
build-perf/revet_perf load --path /app/form --post --conns 8
build-perf/revet_perf load --path /app/plain --conns 1 --server-threads 2 --save lat1
```

`load` prints requests/s and latency percentiles (p50 … p99.9). `--no-gzip`, `--close` (new connection
per request; keep runs short, each one leaves a TIME_WAIT socket) and `--server-threads` vary the setup.

The client shares the machine's cores with the server, so absolute numbers are a floor. For A/B of two
builds use the interleaved runner, which alternates them so drift hits both:

```sh
benchmarks/ab_load.sh old/revet_perf build-perf/revet_perf 5 -- --path /app/page --conns 8 --seconds 2
```

## Flame graphs

```sh
build-perf/revet_perf flame html_table                          # a benchmark
build-perf/revet_perf load --path /app/page --flame page.svg    # the server under load
build-perf/revet_perf flame --pid $(pgrep -n myapp) --seconds 10 --out myapp.svg   # any running app
build-perf/revet_perf fold some.sample.txt --out some.svg       # existing profiler output
```

Each writes a self-contained SVG (click to zoom, Ctrl/⌘-F to search), a `.folded` file in the standard
collapsed-stack format (works with speedscope, inferno, flamegraph.pl), and prints the top frames by
self time. On macOS the sampler is `sample` (no setup); on Linux it is `perf record -g` (needs
`perf_event_paranoid` ≤ 1 or root). Idle threads waiting in `kevent`, `cond_wait`, `poll` etc. are
dropped; `--idle` keeps them.

To profile a production app, sample it while a client hits the slow page:

```sh
revet_perf flame --pid $(lsof -t -iTCP:3040 -sTCP:LISTEN) --seconds 5 --out app.svg &
oha -z 5s -c 1 http://127.0.0.1:3040/
```

## What the server does per request

- One request thread (the leader) waits in `kevent`/`epoll_wait`; when a connection becomes readable it
  passes leadership on and serves that connection itself, so a request costs one thread wakeup.
  Connections are one-shot registered, so only one thread serves a connection at a time, and idle
  keep-alive connections hold no thread.
- Cookie seal/unseal reads the key from memory after `web::listen()` starts (`crypto::freeze_key()`).
  `csrf::middleware` then remembers, per thread, the last 4 cookies it opened (matched in constant
  time), so a returning browser costs no decryption.
- Responses over 1 KB with a compressible type are gzipped with vendored zlib-ng (level 1).
- SQLite: every pooled connection keeps up to 128 prepared statements keyed by SQL text, so a query
  that runs on every request is parsed and planned once per connection. Write queries with `?`
  placeholders, not formatted values, or every distinct value becomes a new statement.
  `query_as<…>` and `scalar<T>` read INTEGER and TEXT columns natively instead of via text.

## SQLite

Engine `sqlite` links a bundled SQLite 3.55 (`cmake/sqlite_bundled.cmake`) with stock defaults,
never whatever the system provides. macOS's libsqlite3, which builds used to pick up silently,
pins every page through a purgeable-memory cache (a kernel call per page) and takes the WAL lock
with `fcntl` on every read; in `revet_perf flame db_sqlite_point_lookup` those were 77% of the
time and Revet's own code under 3%. The bundled build writes a WAL frame in one `pwrite`, syncs
checkpoints with `F_BARRIERFSYNC` on Apple platforms, and is compiled with a PGO profile trained on
the SQLite test suites (`scripts/sqlite_pgo.sh`). Pool connections open with `SQLITE_OPEN_NOMUTEX`
(each is leased to one thread at a time).

100 interleaved rounds, macOS system SQLite 3.54 vs bundled, medians; every CI excludes zero:

| `db_sqlite_*` | system | bundled | change | rounds faster |
|---|---:|---:|---:|---:|
| point_lookup | 1.98 µs | 1.01 µs | −49% | 100/100 |
| 10_queries_per_req | 24.5 µs | 13.4 µs | −46% | 100/100 |
| count no-arg | 1.31 µs | 0.80 µs | −39% | 100/100 |
| point select | 1.36 µs | 0.84 µs | −38% | 100/100 |
| query no-arg 5-row | 1.74 µs | 1.19 µs | −32% | 100/100 |
| write txn 2-update | 10.7 µs | 7.4 µs | −31% | 98/100 |
| model 50-row | 4.62 µs | 3.56 µs | −23% | 100/100 |
| select 50-row | 4.82 µs | 3.76 µs | −22% | 100/100 |
| insert_txn 20 | 432 µs | 341 µs | −21% | 100/100 |
| strings 50-row | 8.51 µs | 7.74 µs | −9% | 100/100 |

Fast `secure_delete` and the 500000-parameter limit cost nothing measurable (100 rounds against the
same build without them: every CI includes zero).

## Reference numbers

Apple M-series, macOS, `request_threads` = 10, client on the same machine, 2026-12-17. Before: the
framework without these changes. Medians of 50 interleaved rounds (load, gzip) or 20 (middleware).

| | before | after |
|---|---:|---:|
| `/app/plain`, 1 connection: p50 / req/s | 20.5 µs / 47.8k | 17.2 µs / 56.6k |
| `/app/page` gzip, 8 connections: req/s / p50 | 78.3k / 93.0 µs | 87.4k / 84.4 µs |
| gzip 4 KB HTML | 4.16 µs | 1.65 µs |
| `csrf::middleware`, GET with a valid cookie | 428 ns | 276 ns |
| `security::middleware` headers | 340 ns | 247 ns |

SQLite: see [SQLite](#sqlite).
