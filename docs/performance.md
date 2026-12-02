# Performance & Benchmarking

`capi`'s fast path is designed to minimize allocations, copies, and syscalls per request while preserving strict HTTP/1 framing and bounded memory.

## Hot-Path Architecture (0.5.0)

- **Zero-allocation request parsing & routing:** HTTP parsing produces `capi_str` views over the reusable connection input buffer; route lookup walks the pre-built segment trie with zero heap allocation.
- **Incremental header scanning:** `src/http.c` tracks `scan_offset` across fragmented TCP reads, eliminating $O(N^2)$ rescanning for `\r\n\r\n`.
- **Vectored I/O & optimistic writes:** Response headers serialize into a small `head` buffer while the response body remains in `body`, avoiding a full-body copy. `sendmsg(..., MSG_NOSIGNAL)` or `writev` transmits both buffers together, and an optimistic nonblocking write attempts immediate completion before arming `WRITE` readiness in `epoll`/`kqueue`.
- **Cached RFC 7231 `Date`:** Formatted into a `_Thread_local` cache at most once per wall-clock second.
- **Direct `capi_printf`:** Formats straight into the response buffer without allocating from the request arena.
- **$O(\text{active})$ connection tracking & idle shrinking:** Active sockets live in a dense slot array for $O(\text{active})$ 50 ms timeout sweeps. Oversized keep-alive buffers (> 64 KiB input/body or > 16 KiB head) shrink automatically when returning to idle.
- **Pre-allocated worker job slots:** `capi::workers` pre-allocates job slots up front so `capi_work_submit` avoids per-job heap allocations inside the pool.
- **Kernel-backed reactors:** Linux uses `epoll`, 64-bit macOS/BSD uses `kqueue` (with batched filter updates), and `-DCAPI_FORCE_POLL=ON` forces the portable `poll` backend for testing and comparison.

---

## Single-Endpoint Load Generator (`capi_bench`)

`tools/bench.c` builds `capi_bench`, a nonblocking `poll`-based HTTP/1.1 keep-alive load generator with one in-flight request per connection:

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
./build/capi_hello 8080

# In a second terminal:
./build/capi_bench 127.0.0.1 8080 1 10000
./build/capi_bench 127.0.0.1 8080 64 100000
./build/capi_bench ::1 8080 64 100000 / --csv
```

### Usage & Capabilities

```text
capi_bench <host> <port> <connections> <requests> [path] [--csv]
```

- **Host & protocol:** Resolves IPv4, IPv6, and hostnames via `getaddrinfo(..., AF_UNSPEC, SOCK_STREAM, AI_NUMERICSERV)`. Uses `TCP_NODELAY`, HTTP/1.1 keep-alive, and validates `HTTP/1.1 200 ` + exact `Content-Length` on every response.
- **Dynamic response buffers:** Each connection starts with a `4 KiB` buffer and grows dynamically up to `64 KiB` (maximum `65,535` wire bytes).
- **Bounds:** `port` `1..65535`, `connections` `1..4096`, `requests` `1..10,000,000`, `connections <= requests`, `path` starting with `/` (max 2048 bytes, no control bytes/spaces), 5-second stall timeout. `[path]` and `[--csv]` are position-independent after `<requests>`.
- **Output:** Human-readable throughput + sorted exact `p50` / `p95` / `p99` end-to-end latency (excluding connect setup), or `--csv` emitting `connections,requests,seconds,rps,p50_ms,p95_ms,p99_ms,wire_bytes`.

---

## Reproducible Multi-Workload Benchmark Matrix (`tools/measure.sh`)

For a full repeated matrix across both the native reactor (`epoll`/`kqueue`) and forced `poll`:

```sh
# Full matrix (180 runs × 100,000 requests = 18M requests):
./tools/measure.sh docs/benchmarks/my-machine
open docs/benchmarks/my-machine/index.html   # macOS; or open in any browser

# Fast smoke run (CAPI_PERF_REQUESTS accepts 256..10000000):
CAPI_PERF_REQUESTS=1000 ./tools/measure.sh docs/benchmarks/smoke
```

If `[destination]` is omitted, `tools/measure.sh` writes to `docs/benchmarks/YYYY-MM-DD`.

### What `measure.sh` Tests (`tools/perf_server.c`)
`capi_perf_server` binds an ephemeral loopback port, seeds an in-memory SQLite table with 1,000 rows, and exposes **six workloads** tested at `1, 8, 32, 64, 256` persistent connections × `3` rounds (round 2 reverses workload and concurrency order), with `5,000` warmup requests before every measured run:

| Workload | Route | Description |
| --- | --- | --- |
| `text` | `GET /text` | 17-byte `text/plain` response |
| `json` | `GET /json` | Static JSON status object |
| `route` | `GET /users/42?name=Ada%20Lovelace` | Parameterized route + `/users` middleware + `capi_param_i64` + `capi_query` + `capi_json_string` |
| `bulk` | `GET /bulk` | 16 KiB `application/octet-stream` body |
| `template` | `GET /template` | Precompiled HTML template rendering 10 escaped items |
| `sqlite` | `GET /sqlite` | 10-row in-memory SQLite `SELECT` + `capi_sqlite_copy_text` + JSON serialization |

The script records machine/compiler/SHA-256 metadata in `environment.txt`, raw measurements in `results.csv`, and runs `capi_perf_report` to generate a self-contained HTML/CSS/SVG notebook:

```sh
./build-perf-native/capi_perf_report \
  docs/benchmarks/2026-11-11/results.csv \
  docs/benchmarks/2026-11-11/environment.txt \
  docs/benchmarks/2026-11-11/index.html
```

---

## Published Reference Measurements

See the [2026-11-11 HTML performance notebook](benchmarks/2026-11-11/index.html), [raw CSV](benchmarks/2026-11-11/results.csv), and [environment record](benchmarks/2026-11-11/environment.txt).

### Repeated 0.4 Matrix (Apple M1, macOS 27.0.1, Apple Clang 21.0.0)
All 180 runs (18 million requests) completed with zero errors across 266.55 seconds of measured intervals. At **64 connections** (median of 3 runs; p99 is median of per-run p99s):

| Workload | kqueue median req/s | poll median req/s | kqueue median p99 | poll median p99 |
| --- | ---: | ---: | ---: | ---: |
| Plain text | 147,898 | 157,337 | 0.625 ms | 0.552 ms |
| Static JSON | 152,742 | 147,037 | 0.715 ms | 0.749 ms |
| Route + query + middleware | 146,759 | 146,773 | 0.595 ms | 0.650 ms |
| 16 KiB response | 102,865 | 114,510 | 1.146 ms | 0.855 ms |
| Ten-item template | 114,634 | 116,404 | 0.793 ms | 0.813 ms |
| Ten-row SQLite read + JSON | 75,307 | 78,586 | 1.183 ms | 1.150 ms |

### Initial 0.1.0 Local Measurement (Apple Clang 21.0.0, `-O3 -DNDEBUG`, kqueue, `GET /`)

| Connections | Requests | Elapsed | Requests/s | p50 | p95 | p99 |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 1 | 10,000 | 0.269 s | 37,172 | 0.020 ms | 0.033 ms | 0.111 ms |
| 64 | 100,000 | 0.683 s | 146,463 | 0.378 ms | 0.502 ms | 0.866 ms |

> **Methodology caveat:** Loopback benchmarks share CPU between client and server and do not include TLS, network RTT, or disk durability. Always measure your actual service from a separate load-generating host with realistic payloads, middleware, and concurrency.

---

## Practical Tuning Checklist

1. **Always measure Release builds** (`-DCMAKE_BUILD_TYPE=Release`); sanitizer builds carry heavy runtime overhead.
2. **Keep event-loop handlers short:** Offload blocking SQLite queries, filesystem I/O, or slow CPU loops to [`capi::workers`](workers.md).
3. **Reuse prepared SQLite statements** with [`capi_sqlite_use`](sqlite.md#2-long-lived-cached-statements-capi_sqlite_use) on hot SQLite endpoints.
4. **Right-size buffer and arena limits** via `capi_app_limits` and observe real peak arena usage with `report->arena_bytes` in `capi_on_finish`.
5. **Raise OS file descriptor limits (`ulimit -n`)** above `max_connections + 64`.
6. **Scale horizontally** by running multiple independent processes behind a reverse proxy (or sharing one frozen `capi_app` across threads).
