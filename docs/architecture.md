# Architecture & Internals

This document explains how `capi` 0.5.0 is structured under the hood: its source modules, request lifecycle, memory model, routing trie, reactor backends, vectored I/O path, concurrency rules, and asynchronous handoff queue.

## Design Principles

1. **Zero external dependencies in the core.** `libcapi` depends only on C11 (including `<stdatomic.h>`) and standard POSIX system calls. Optional features (`sqlite`, `templates`, `workers`) live in separate libraries under `extras/`.
2. **Explicit ownership and bounded memory.** Every allocation has a clear owner and a hard cap: header limits, body limits, response limits, arena budgets, connection limits, and worker queue capacities.
3. **Zero per-request routing or parse allocation.** Request views (`capi_str`) point directly into the connection's reusable input buffer; route matching walks a pre-built segment trie without allocating.
4. **One event loop per server.** All socket I/O, handlers, middleware, deferred cleanup, and async completion callbacks execute on the server's single thread. Blocking work moves explicitly to `capi::workers` or a custom `<capi_async.h>` executor.
5. **Immutable apps while serving.** Once a `capi_server` is attached to a `capi_app`, route/middleware/limit mutations are frozen, allowing multiple servers on separate threads to share one app without locks on the hot path.

## Module Map

### Core Library (`src/` + `include/capi.h`, `include/capi_async.h`)

| File | Responsibility |
| --- | --- |
| `src/internal.h` | Shared private structs (`cp_buf`, `cp_arena`, `cp_node`, `cp_route`, `capi_app`, `capi_ctx`, `cp_reactor`) and internal prototypes |
| `src/capi.c` | App creation/destruction, app-owned resource cleanup, limits, `capi_use`, live-app freeze counter (`active_servers`), request pipeline (`advance`, `capi_next`), finalization, `capi_dispatch` |
| `src/cors.c` | Built-in CORS middleware (`capi_cors_use`) with preflight `OPTIONS` handling, `Vary: Origin`, and wildcard+credentials safety checks |
| `src/buffer.c` | Growable `cp_buf` (512 B initial, doubling, `cp_buf_printf`, `cp_buf_shrink`), `capi_str` helpers, `cp_arena` bump allocator, LIFO `capi_defer` cleanup |
| `src/trie.c` | Allocation-free `cp_route_validate`, segment trie insertion with OOM rollback, depth-first backtracking matcher, full trie deep-cloning for atomic router inclusion |
| `src/router.c` | `capi_router` builder, prefix joining, conflict detection, nested snapshot inclusion, transactional trie swap into `capi_app` |
| `src/http.c` | Zero-allocation strict HTTP/1.0 and HTTP/1.1 parser, incremental `\r\n\r\n` `scan_offset`, framing/header validation, `Connection` token parsing |
| `src/input.c` | Percent-decoding query/form/path lookups, RFC 6265 cookie parsing, `capi_cursor` iterators, strict `i64`/`u64`/`f64`/`bool` parsing |
| `src/response.c` | Status/header/`Set-Cookie`/body writers, direct `capi_printf` formatting, per-thread cached RFC 7231 `Date`, header-only serialization (`cp_serialize_head`) and combined serialization (`cp_serialize`) |
| `src/json.c` | RFC 3629 UTF-8 validation (`capi_utf8_valid`), JSON string escaping, arena-backed RFC 8259 JSON parser, and zero-allocation structured `capi_json_writer` |
| `src/observe.c` | Error/outcome name tables, monotonic atomic `capi_request_id`, first-error-wins `cp_fail` / `capi_on_error`, exactly-once `capi_on_finish` |
| `src/openapi.c` | Automatic OpenAPI 3.1.0 trie walker & JSON serializer, RFC 8259 JSON validator, deep-copied route/router metadata, and XSS-safe Swagger UI HTML handler |
| `src/reactor.c` | Compile-time backend selection (`epoll`, 64-bit `kqueue`, `poll` / `CAPI_FORCE_POLL`), level-triggered read/write watch switching |
| `src/server.c` | Nonblocking listener/accept loop with peer IP capture and atomic server stats, O(1) active/free connection slot tables, ABA-safe generation keys, vectored I/O (`sendmsg`/`writev`), optimistic writes, idle buffer shrinking, 50 ms timeout sweeps, wake pipe, lock-free MPSC `<capi_async.h>` completion queue |
| `src/static.c` | Hardened static file & directory serving (`openat` + `O_NOFOLLOW`, MIME detection, `ETag`/`Last-Modified`/`304`, single byte `Range`/`206`/`416`) |

### Optional Libraries (`extras/`)

| File | Public Header | Responsibility |
| --- | --- | --- |
| `extras/sqlite.c` | `include/capi_sqlite.h` | Thin SQLite3 wrapper: `NOMUTEX` open, `capi_defer`-backed statement finalization/reset, text/blob binding & arena copies, managed transactions |
| `extras/template.c` | `include/capi_template.h` | Bytecode-compiled Mustache-subset template engine: parser with line/column diagnostics, bounded renderer, HTML escaping, partials |
| `extras/workers.c` | `include/capi_workers.h` | Bounded POSIX thread pool with pre-allocated job slots, per-worker `init`/`dispose`, cooperative cancellation, refcounted teardown, bridged via `<capi_async.h>` |

### Tools (`tools/`)

| File | Responsibility |
| --- | --- |
| `tools/capi.c`, `tools/generate.c` | Dependency-free C11 CLI (`capi new`, `capi generate resource`, `capi routes`) with embedded templates from `tools/templates/` |
| `tools/bench.c` | Nonblocking `poll` HTTP/1.1 load generator with IPv4/IPv6 `getaddrinfo`, dynamic 4–64 KiB response buffers, and percentile sorting |
| `tools/perf_server.c`, `tools/perf_report.c`, `tools/measure.sh` | Reproducible 6-workload benchmark server, runner, and self-contained HTML/SVG report generator |
| `tools/check.sh`, `tools/install-hooks.sh` | Local CI matrix script and staged-snapshot Git pre-commit hook installer |

## Request Lifecycle

Every HTTP request follows one unified pipeline, whether driven by the live event loop (`capi_server_run`) or in-memory (`capi_dispatch`):

```mermaid
flowchart TD
    A["Socket accepts / reads bytes into c->input"] --> B["Incremental HTTP/1 parse (src/http.c)"]
    B -->|"Incomplete (0)"| A
    B -->|"Parse error (400/413/417/431/501/505)"| K["Serialize error response & mark close"]
    B -->|"Valid request (1)"| C["Segment trie lookup (src/trie.c)"]
    C --> D["App middleware chain (capi_use)"]
    D --> E{"Matched route?"}
    E -->|"Yes"| F["Router middleware chain (capi_router_use)"]
    F --> G["Endpoint handler"]
    E -->|"No (404 / 405 / auto OPTIONS)"| H["not_found or Allow/405/204"]
    G --> I{"Async handoff?"}
    H --> J["Middleware unwinds"]
    I -->|"No (sync)"| J
    I -->|"Yes (capi_async_begin)"| M["Middleware unwinds; fd unwatched"]
    M --> N["Producer thread runs work"]
    N -->|"capi_async_complete + wake pipe"| O["Event loop runs done(ctx, data)"]
    M -.->|"Timeout / shutdown"| P["Cancel token, emit finish, pin buffers"]
    P -.->|"Late complete"| Q["done(NULL, data) -> capi_defer -> free"]
    J --> R["capi_defer cleanup (LIFO)"]
    O --> R
    R --> S{"ctx->failed?"}
    S -->|"Yes"| T["Substitute clean 500 & mark close"]
    S -->|"No"| U["Serialize headers + cached Date"]
    T --> U
    K --> U
    U --> V["Optimistic vectored I/O (sendmsg/writev)"]
    V -->|"Partial write"| W["Arm WRITE readiness in reactor"]
    W --> V
    V -->|"All bytes sent"| X["Emit capi_on_finish (CAPI_OUTCOME_SENT)"]
    X --> Y{"Keep-alive?"}
    Y -->|"Close"| Z["Close socket & free buffers"]
    Y -->|"Pipelined bytes remain"| B
    Y -->|"Idle keep-alive"| AA["Shrink oversized buffers & arm READ"]
```

Key ordering invariants:
1. **Parse errors never enter middleware.** A malformed request produces its 4xx/5xx error response directly and closes the connection.
2. **Middleware unwinds before async completion.** Code after `capi_next(ctx)` executes synchronously when the handler returns — before a background worker finishes and before failure substitution. Use `capi_on_finish` for final logging/metrics.
3. **`capi_defer` runs in LIFO order before arena teardown.** Request views (`capi_path`, `capi_body`, etc.) and `capi_alloc` memory remain valid throughout all deferred cleanups, including on cancelled async requests.
4. **Response substitution happens after cleanup.** If a deferred cleanup (such as a failed SQLite rollback) calls `capi_fail_with`, the client still receives a clean `500 Internal Server Error`.

## Memory & Buffer Architecture

### Dynamic Buffers (`cp_buf`)

Used for per-connection input (`c->input`), response headers (`c->head`), and response body (`c->body`):
- Initial allocation starts at **512 bytes** and doubles until capped at the configured limit.
- `capi_printf` formats directly into `ctx->output` via `cp_buf_printf` (zero arena usage).
- Connections reuse their buffers across keep-alive requests to avoid repeated `malloc`/`free` churn.
- When a connection finishes a response with no pipelined bytes remaining, oversized buffers are freed back to the OS:
  - `c->input` and `c->body`: shrunk if `cap > 65536` (64 KiB).
  - `c->head`: shrunk if `cap > 16384` (16 KiB).

### Request Arena (`cp_arena`)

`capi_alloc(ctx, bytes)` allocates from a per-request singly-linked list of bump-allocated blocks:

- **Alignment:** Every block's data region and every returned pointer is aligned to `alignof(max_align_t)`.
- **Zeroing:** Every returned allocation is zero-initialized (`memset(ptr, 0, bytes)`).
- **Block sizing:** New blocks request `max(2048, aligned_bytes)` payload bytes, clamped to the remaining budget minus `sizeof(cp_arena)` and aligned down.
- **Budgeting:** Every new block charges `sizeof(cp_arena) + block_capacity` against `limits.max_arena_bytes` (default **1 MiB**).
  - `ctx->arena_reserved` tracks currently reserved bytes.
  - `ctx->arena_peak` records the high-water mark reported in `capi_request_report.arena_bytes`.
- **What uses the arena:**
  - `capi_alloc` calls
  - Copied response headers (`capi_set_header` / `capi_add_header`)
  - Decoded query/form keys and values (`capi_query`, `capi_form`, `capi_query_next`, `capi_form_next`)
  - `capi_defer` cleanup nodes
  - `capi::sqlite` transaction handles and copied text/blob columns
- **What does NOT use the arena:**
  - Request input buffer (`max_header_bytes + max_body_bytes`)
  - Response body buffer (`max_response_bytes`), including `capi_write` and `capi_printf`
  - Response header wire buffer (`max_header_bytes + 1024`)
  - Application `malloc` calls outside `capi_alloc`

## Segment Trie & Atomic Routers

Routes are stored in a segment trie (`src/trie.c`):

- Each `cp_node` has:
  - A singly-linked list of literal segment children (`children` / `sibling`)
  - At most one parameter child (`:name`)
  - At most one terminal wildcard child (`*name`)
  - An 8-slot method table (`routes[CAPI_GET .. CAPI_ANY]`)
- Trailing slashes are explicit: `/users/` appends an empty-string literal child under `/users`, keeping `/users` and `/users/` distinct without extra flags.
- **Precedence:** At every segment, matching tries **literal → parameter → wildcard** with depth-first backtracking. Registration order never changes precedence.
- **Root catch-all:** If `/` has no direct route, `/*rest` matches with an empty capture (`len = 0`).
- **Atomic router inclusion (`capi_include_router`):**
  1. Validates the prefix and checks for empty routers (an empty router is a fast no-op).
  2. Deep-clones the app's existing trie (`cp_clone_app_routes`) into a staging tree.
  3. Registers every route from the router into the staging tree with flattened middleware (`[router_middleware..., child_middleware...]`).
  4. On success, atomically swaps `app->root` with the staging tree and frees the old tree.
  5. On any conflict, limit violation, or allocation failure, frees the staging tree and leaves the live app untouched.

Because `cp_route_validate` performs pattern checks without heap allocation, `capi_router_route` and `capi_router_include` validate paths directly without constructing temporary apps.

## Reactor, Vectored I/O & Event Loop

### Backend Selection (`src/reactor.c`)

Selected at compile time (inspectable at runtime via `capi_server_backend()`):

| Backend | Selection Condition | Mechanism |
| --- | --- | --- |
| `epoll` | Linux (`__linux__`) and `!CAPI_FORCE_POLL` | `epoll_create1(EPOLL_CLOEXEC)` |
| `kqueue` | macOS / FreeBSD / OpenBSD / NetBSD, `!CAPI_FORCE_POLL`, and 64-bit `uintptr_t` | `kqueue()` + `FD_CLOEXEC`; batches enable/disable in one `kevent()` call |
| `poll` | Fallback or `-DCAPI_FORCE_POLL=ON` | Pre-allocated `struct pollfd` array sized to `max_connections + 2` |

### Connection Tracking & ABA Protection

- Connection slots are preallocated up to `max_connections` (default `4096`, max `65536`), with lightweight slot structs — body/input buffers are only allocated when data actually arrives.
- Active connections are tracked in a dense `active_slots[]` array with $O(1)$ swap-remove and $O(\text{active})$ timeout sweeps (every **50 ms**), plus an $O(1)$ `free_slots[]` stack.
- Each accepted connection increments a non-zero 32-bit `generation` counter and packs `((uint64_t)generation << 32) | slot` as its reactor key. Stale events referencing a closed/reused slot are ignored safely.

### Zero-Copy Body Serialization & Optimistic Writes

- During response preparation, `cp_serialize_head` formats only the status line, headers, cached RFC 7231 `Date` (computed at most once per wall-clock second per thread via `gmtime_r`), `Content-Length`, and `Connection` into `c->head`.
- The response body remains in `c->body` without copying into a combined wire buffer.
- `send_parts` transmits `c->head` and `c->body` together via vectored I/O:
  - `sendmsg(..., MSG_NOSIGNAL)` on platforms with `MSG_NOSIGNAL` (Linux, modern BSDs)
  - `writev(...)` with `SO_NOSIGPIPE` set on accepted sockets (macOS/BSD)
- Immediately after a response is serialized, `drive_write` attempts an **optimistic nonblocking write** (up to `CP_BUDGET` = 64 KiB). On fast sockets, small responses drain completely in the same turn without ever arming write readiness in `epoll`/`kqueue`.
- Fairness guards prevent any single busy connection or burst from starving others:
  - `CP_BUDGET = 65536` bytes per read or write turn per connection.
  - `CP_BATCH = 128` accepts, completions, or reactor events processed per loop turn.

## Concurrency, Live-App Freeze & Async Handoff

### Threading Model & Live-App Freeze

- `capi_server_listen` atomically increments `app->active_servers` (`memory_order_acq_rel`), and `capi_server_free` decrements it.
- While `active_servers > 0`, the app is **frozen**: `capi_route`, `capi_use`, `capi_app_limits`, and `capi_include_router` fail cleanly with `-1`, and `capi_not_found` is ignored.
- Runtime server errors live on `capi_server` (`capi_server_error`, formatted with thread-safe `strerror_r`), never mutating the shared `capi_app`.
- Because a frozen `capi_app` is strictly read-only on the request path (except for the atomic `next_id` counter), multiple `capi_server` instances on separate threads may share one `capi_app` concurrently — provided your handlers, callbacks, and registration `void *data` are thread-safe.

### Lock-Free Async Completion Queue (`<capi_async.h>`)

When a handler calls `capi_async_begin(ctx)` (directly or via `capi_work_submit`):

1. The connection fd is unwatched in the reactor (applying TCP backpressure while work runs), and `server->in_flight` is incremented (bounded by `max_connections`).
2. The producer thread runs independently without touching `capi_ctx`. It may poll `capi_async_cancelled(pending)` (acquire-load).
3. When done, the producer calls `capi_async_complete(pending, done, data)`:
   - Increments `server->posting` so `capi_server_run` waits until the wake write finishes.
   - Lock-free CAS-pushes `pending` onto the MPSC Treiber stack `server->completed`.
   - Writes 1 byte to the nonblocking wake pipe `server->wake[1]`.
   - Decrements `server->posting`.
4. The event loop wakes up, atomically swaps `server->completed` with `NULL`, reverses the stack into FIFO order, and runs up to 128 completions per turn on the loop thread.
5. **Cancellation safety:** If a request times out (`async_timeout_ms`) or the server stops before the producer finishes, `connection_close` marks `pending->cancelled = true`, detaches the connection, and **transfers ownership of `c->input` and `c->body` onto `pending`** so request views and arena allocations stay valid until the producer eventually calls `capi_async_complete`. The loop then runs `done(NULL, data)`, `capi_defer` cleanups, and frees the pinned buffers.
6. If the reactor itself encounters a fatal wait error, `capi_server_run` closes active sockets and falls back to polling `wake[0]` until all `in_flight` and `posting` async work finishes cleanly.
