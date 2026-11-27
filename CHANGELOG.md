# Changelog

## 0.5.0

- **Core safety & concurrency**
  - Server runtime errors now live on `capi_server` (`capi_server_error`) and use thread-safe `strerror_r()`, keeping shared `capi_app` instances strictly immutable while serving.
  - Enforced live-app freeze while one or more `capi_server` instances are attached (`capi_route`, `capi_use`, `capi_app_limits`, and `capi_include_router` fail cleanly if called on a live app).
  - Fixed `capi_work_submit` lock scope so `capi_async_begin` and user `capi_on_error` callbacks never execute while holding `pool->mutex`.
  - Fixed `kqueue` read-only descriptor registration (`wake[0]`, `listener`), batched `unwatch` deletes into a single `kevent()` syscall, and guarded 64-bit `uintptr_t` key packing.
  - Eliminated $O(N^2)$ header rescanning on fragmented inputs via incremental `scan_offset` tracking.
  - Updated examples and scaffolds to use POSIX `sigaction` with `_Atomic(capi_server *)`.
- **Architecture & hot-path efficiency**
  - Decomposed the core into `src/buffer.c`, `src/trie.c`, `src/response.c`, `src/reactor.c`, `src/capi.c`, `src/http.c`, `src/input.c`, `src/json.c`, `src/observe.c`, `src/router.c`, and `src/server.c`.
  - Eliminated full-body `c->wire` copies in `capi_server` using vectored I/O (`sendmsg`/`writev`), added optimistic nonblocking writes before arming `WRITE` readiness, cached RFC 7231 `Date` formatting per second, formatted `capi_printf` directly into `cp_buf`, added $O(\text{active})$ connection tracking, added an idle keep-alive buffer shrink threshold, and pre-allocated `capi_job` slots inside `capi_workers`.
  - Extracted allocation-free `cp_route_validate()` so `capi_router` no longer allocates throwaway `capi_app` probes.
- **Public API & extras**
  - Added `capi_add_header`, `capi_remove_header`, `capi_utf8_valid`, `CAPI_STR`, `capi_str_from`, `capi_str_caseeq`, `capi_query_next`, `capi_form_next`, and `capi_server_error`.
  - Added `capi_sqlite_copy_blob` and `capi_sqlite_use` (reset/clear-bindings cleanup for long-lived prepared statements).
  - Added `line` and `column` to `capi_template_error`, added `CAPI_OBJECT_FROM` / `CAPI_LIST_FROM`, and replaced unconditional 1 MiB startup allocation in `capi_template_load`.
  - Generated CRUD resources now export `resource_<name>_router(sqlite3 *db)` alongside `resource_<name>_register`, use `capi_utf8_valid`, and clear `Location` if commit fails.
- **Tooling & tests**
  - Removed the 112 KiB stack frame in `tools/generate.c`, accepted position-independent CLI flags (`--sqlite`, `--dry-run`, `-h`, `-v`), added IPv6/dynamic-buffer support in `tools/bench.c`, and made `tools/measure.sh` fall back between `sha256sum` and `shasum`.
  - Expanded test coverage for `CAPI_ERROR_HEADER_LIMIT`, invalid `capi_redirect` statuses, IPv6 loopback, `max_connections` saturation, partial-write backpressure observability, live-app freeze, and expanded compiler-contract checks; initialized `tests/fuzz.c` app once for higher fuzz throughput.

## 0.4.0

- Added compiler checks (`CAPI_NODISCARD`, `CAPI_PRINTF`), structured first-error diagnostics (`capi_on_error`, `capi_request_error`), transport-finished reports (`capi_on_finish`), arena memory budgets (`max_arena_bytes`), typed input result codes (`capi_input_result`), and reusable `capi_router` groups.
- All ten test suites passed in native, poll, shared, ASan/UBSan, and ThreadSanitizer builds; HTTP/input and template fuzzers completed >1M combined inputs without crashes.

## 0.3.0

- Added optional bounded POSIX worker pool (`capi::workers`) and low-level `<capi_async.h>` handoff API with cooperative cancellation and lifetime pinning.
- Passed core, network, worker, async SQLite, template, and notes suites across native, poll, shared, ASan/UBSan, and ThreadSanitizer builds.

## 0.2.0

- Added optional SQLite adapter (`capi::sqlite`), compiled HTML templates (`capi::templates`), URL-encoded form decoding, and the Fieldnotes example app.

## 0.1.0

- Initial dependency-free C11 HTTP/1 event-loop core (`epoll`/`kqueue`/`poll`), segment trie router, middleware pipeline, arena allocator, and `capi_dispatch`.
