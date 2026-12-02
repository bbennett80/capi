# Reliability, Errors & Observability

`capi` includes compile-time contract checks, structured first-error diagnostics, exactly-once transport request reports, monotonic per-app request IDs, and bounded per-request arena budgets — all inside the dependency-free core (`<capi.h>`).

---

## Compile-Time Checks

On GCC and Clang, `<capi.h>` enables two zero-overhead compile-time safety attributes:

1. **`CAPI_PRINTF(2, 3)` on `capi_printf`:** Type-checks format strings and arguments using standard `printf` rules.

```c
size_t count = 42;
capi_printf(ctx, "{\"count\":%zu}", count); /* OK */
/* capi_printf(ctx, "%d", count);           // Compiler warning! */
```

2. **`CAPI_NODISCARD` on critical functions:** Warns if you ignore the return value of app/router/limit setup (`capi_route`, `capi_use`, `capi_app_limits`, `capi_router_*`, `capi_include_router`), `capi_defer`, all input helpers (`capi_query*`, `capi_form*`, `capi_*_i64`), `capi_dispatch`, `capi_server_listen`, `capi_server_run`, `capi_async_begin`, `capi_workers_new`, `capi_work_submit`, `capi_template_compile`/`load`, and all `capi_sqlite_*` functions.

Response writers (`capi_write`, `capi_printf`, `capi_text`, `capi_html`, `capi_json`, `capi_json_string`, `capi_set_header`, `capi_add_header`, `capi_redirect`, `capi_render`) are intentionally **not** `CAPI_NODISCARD` because any failure automatically taints `ctx` for clean 500 substitution.

---

## Structured Errors (`capi_error`, `capi_on_error`)

```c
typedef enum {
    CAPI_ERROR_NONE, CAPI_ERROR_APPLICATION, CAPI_ERROR_ARGUMENT,
    CAPI_ERROR_STATUS, CAPI_ERROR_HEADER, CAPI_ERROR_RESERVED_HEADER,
    CAPI_ERROR_HEADER_LIMIT, CAPI_ERROR_RESPONSE_LIMIT, CAPI_ERROR_MEMORY_LIMIT,
    CAPI_ERROR_OUT_OF_MEMORY, CAPI_ERROR_FORMAT, CAPI_ERROR_UTF8,
    CAPI_ERROR_TEMPLATE, CAPI_ERROR_DATABASE, CAPI_ERROR_IO
} capi_error_code;

typedef struct {
    capi_error_code code;
    const char *operation; /* borrowed, bounded (<= 63 B) operation name; no request data */
    const char *message;   /* static description */
    int system_error;      /* OS errno when applicable, otherwise 0 */
} capi_error;

const char *capi_error_name(capi_error_code code);
const char *capi_error_message(capi_error_code code);
capi_error capi_request_error(const capi_ctx *ctx);
uint64_t capi_request_id(const capi_ctx *ctx);

typedef void (*capi_error_fn)(uint64_t request_id, const capi_error *error, void *data);
void capi_on_error(capi_app *app, capi_error_fn handler, void *data);
void capi_fail(capi_ctx *ctx);
void capi_fail_with(capi_ctx *ctx, capi_error_code code, const char *operation);
```

### Complete Error Code Reference

| Code | `capi_error_name` | `capi_error_message` | Typical Triggers / Operations |
| --- | --- | --- | --- |
| `CAPI_ERROR_NONE` | `"none"` | `"no error"` | No internal error occurred |
| `CAPI_ERROR_APPLICATION` | `"application"` | `"application marked the request failed"` | `capi_fail(ctx)` (`"capi_fail"`) or `capi_fail_with` |
| `CAPI_ERROR_ARGUMENT` | `"argument"` | `"invalid API argument"` | `capi_defer`, `capi_set_header`/`add_header`, `capi_write`, `capi_printf`, `capi_json_string`, `capi_render`, or out-of-range code to `capi_fail_with` |
| `CAPI_ERROR_STATUS` | `"status"` | `"invalid response status"` | `capi_status` outside 200–599, or `capi_redirect` outside 300–399 or equal to 304 |
| `CAPI_ERROR_HEADER` | `"header"` | `"invalid response header"` | Invalid token in header name or control byte (including CR/LF) in value |
| `CAPI_ERROR_RESERVED_HEADER` | `"reserved_header"` | `"reserved response header"` | Setting `Content-Length`, `Connection`, `Transfer-Encoding`, `Trailer`, or `Upgrade` |
| `CAPI_ERROR_HEADER_LIMIT` | `"header_limit"` | `"response header limit exceeded"` | > 64 response headers or total header bytes > `max_header_bytes` |
| `CAPI_ERROR_RESPONSE_LIMIT` | `"response_limit"` | `"response body limit exceeded"` | `capi_write`, `capi_printf`, or `serialize_response` exceeding `max_response_bytes` / header limit |
| `CAPI_ERROR_MEMORY_LIMIT` | `"memory_limit"` | `"request arena memory limit exceeded"` | `capi_alloc` (direct or via headers, `capi_query`/`form`, `capi_defer`, SQLite helpers) exceeding `max_arena_bytes` |
| `CAPI_ERROR_OUT_OF_MEMORY` | `"out_of_memory"` | `"memory allocation failed"` | OS `malloc`/`realloc` failure (`system_error = ENOMEM`) in `capi_alloc`, `capi_write`, `capi_printf`, `capi_async_begin`, `serialize_response`, `serialize_error`, `request_context`, `receive_buffer` |
| `CAPI_ERROR_FORMAT` | `"format"` | `"response formatting failed"` | `vsnprintf < 0` in `capi_printf` |
| `CAPI_ERROR_UTF8` | `"utf8"` | `"invalid UTF-8 in JSON string"` | Invalid UTF-8 bytes passed to `capi_json_string` |
| `CAPI_ERROR_TEMPLATE` | `"template"` | `"template rendering failed"` | Missing partial, depth/step budget exceeded, or invalid data in `capi_render` / `capi_render_with` |
| `CAPI_ERROR_DATABASE` | `"database"` | `"database operation failed"` | Failed deferred rollback (`"capi_sqlite_rollback"`) or application `capi_fail_with(..., CAPI_ERROR_DATABASE, ...)` |
| `CAPI_ERROR_IO` | `"io"` | `"operating system I/O failed"` | Unexpected OS socket/reactor errors (`"recv"`, `"send"`, `"reactor_watch"`, `"socket_event"`, `"event_wait"`) with `system_error = errno` or `EIO` |

Out-of-range enum values return `"unknown"` from `capi_error_name` and `"unknown error"` from `capi_error_message`.

### First-Error-Wins & Privacy Guarantees
- **First failure wins:** The first internal error recorded on a request invokes `capi_on_error` once and is preserved in `capi_request_error(ctx)` and `capi_request_report.error`. Subsequent failures cannot overwrite or mask the root cause.
- **No request data leaks:** Operation strings are copied into a fixed 64-byte buffer (truncated at 63 bytes, zero arena allocation) so error reporting works even after `CAPI_ERROR_MEMORY_LIMIT` or `CAPI_ERROR_OUT_OF_MEMORY`. Clients receive only a generic `500 Internal Server Error`, never internal error details.
- **Normal HTTP client errors are not framework errors:** HTTP 400, 404, 405, 413, 417, 431, 501, 505, timeouts, shutdowns, and peer disconnects (`ECONNRESET`/`EPIPE`) are reported through `capi_on_finish` (`status` / `outcome`), not `capi_on_error`.
- **Manual 500s:** Writing `capi_text(ctx, 500, "...")` does not fire `capi_on_error`; call `capi_fail(ctx)` or `capi_fail_with(ctx, code, "op")` when you want diagnostic reporting and clean 500 substitution.

### Example: Error Callback, `capi_fail_with`, and Inspecting `capi_request_error`

```c
#include <capi.h>
#include <inttypes.h>
#include <stdio.h>
#include <string.h>

static void log_error(uint64_t req_id, const capi_error *err, void *data) {
    (void)data;
    if (err->system_error) {
        char sysbuf[96] = {0};
        (void)strerror_r(err->system_error, sysbuf, sizeof(sysbuf));
        fprintf(stderr, "[req %" PRIu64 "] ERROR %s (%s): %s [os: %s]\n",
                req_id, capi_error_name(err->code), err->operation,
                err->message, sysbuf);
    } else {
        fprintf(stderr, "[req %" PRIu64 "] ERROR %s (%s): %s\n",
                req_id, capi_error_name(err->code), err->operation, err->message);
    }
}

static void charge_card(capi_ctx *ctx) {
    int gateway_failed = 1;
    if (gateway_failed) {
        capi_fail_with(ctx, CAPI_ERROR_APPLICATION, "payment_gateway");
        capi_error cur = capi_request_error(ctx);
        /* cur.code == CAPI_ERROR_APPLICATION, cur.operation == "payment_gateway" */
        (void)cur;
        return;
    }
    capi_json(ctx, 200, "{\"ok\":true}");
}

/* During app setup (before capi_server_listen): */
capi_on_error(app, log_error, NULL);
```

---

## Request-Finished Reports (`capi_on_finish`)

```c
typedef enum {
    CAPI_OUTCOME_SENT,          /* "sent" */
    CAPI_OUTCOME_DISPATCHED,    /* "dispatched" */
    CAPI_OUTCOME_CLIENT_CLOSED, /* "client_closed" */
    CAPI_OUTCOME_TIMEOUT,       /* "timeout" */
    CAPI_OUTCOME_SHUTDOWN,      /* "shutdown" */
    CAPI_OUTCOME_ERROR          /* "error" */
} capi_outcome;

typedef struct {
    uint64_t id;           /* monotonic per-app request ID (starts at 1) */
    capi_str method;       /* borrowed; may be empty for malformed/incomplete requests */
    capi_str path;         /* borrowed; may be empty for malformed/incomplete requests */
    capi_str remote_addr;  /* client IP address; empty for capi_dispatch */
    int status;            /* serialized HTTP status, or 0 if none was prepared */
    capi_outcome outcome;
    uint64_t duration_ms;  /* time as current request through transport completion */
    size_t bytes_sent;     /* wire bytes accepted by socket (0 for capi_dispatch) */
    size_t response_bytes; /* complete serialized wire size, or 0 if not serialized */
    size_t arena_bytes;    /* peak reserved request-arena bytes (including overhead) */
    capi_error error;      /* snapshot of first internal error known at report time */
} capi_request_report;

typedef void (*capi_finish_fn)(const capi_request_report *report, void *data);
void capi_on_finish(capi_app *app, capi_finish_fn handler, void *data);
const char *capi_outcome_name(capi_outcome outcome);
```

### Exact Firing Matrix

`capi_on_finish` fires **exactly once per attempted request**:

| Scenario | Fires? | `outcome` | `status` | `bytes_sent` / `response_bytes` |
| --- | --- | --- | --- | --- |
| Empty idle keep-alive connection closes | **No** | — | — | — |
| Incomplete request disconnects / times out / shuts down | Yes | `client_closed` / `timeout` / `shutdown` | `0` | `0` / `0` |
| Sync response (2xx–5xx) fully handed to OS socket | Yes | `sent` | e.g. `200`, `404`, `500` | `total` / `total` |
| Partial write followed by disconnect / error / timeout / shutdown | Yes | `client_closed` / `error` / `timeout` / `shutdown` | Prepared status | Actual bytes accepted / `total` |
| Async request completes & sends normally | Yes | `sent` | Prepared status | `total` / `total` |
| Async request cancelled by timeout or shutdown | Yes (on socket close) | `timeout` / `shutdown` | `0` | `0` / `0` (no second report after late cleanup) |
| `capi_dispatch` returns `1` (complete or HTTP parse error) | Yes | `dispatched` | Serialized status | `0` / `total` |
| `capi_dispatch` returns `0` (incomplete input) | **No** | — | — | — |
| `capi_dispatch` returns `-1` (unrecoverable OOM/serialize fail) | Yes | `error` | `0` | `0` / `0` |

### Callback Rules & Lifetime
- Callbacks run on the event-loop thread (or caller thread for `capi_dispatch`). If multiple servers share one `capi_app`, synchronize any shared callback state (e.g., atomic counters or a mutex).
- Keep callbacks short. Do **not** reenter dispatch, reconfigure, or free the active app/server from inside a callback (`capi_server_stop` is allowed).
- `report`, `report->method`, `report->path`, and `report->error.operation` are borrowed for the callback duration — copy any values you retain.
- For cancelled async requests, the finish report fires when the socket closes (before late cleanup finishes). If deferred cleanup later records an error, `capi_on_error` fires under the same `request_id`; the earlier finish report is an immutable snapshot.
- `capi_request_id(ctx)` is allocated atomically per app (`1, 2, 3, ...`), making it safe for local log correlation across threads sharing an app (not a globally unique distributed trace ID or secret token).

### Example: Structured Access Logger & Atomic Metrics Counter

```c
#include <capi.h>
#include <inttypes.h>
#include <stdatomic.h>
#include <stdio.h>

typedef struct {
    _Atomic(uint64_t) total_requests;
    _Atomic(uint64_t) server_errors;
    _Atomic(uint64_t) timeouts;
} app_metrics;

static void observe_finish(const capi_request_report *r, void *data) {
    app_metrics *m = data;
    atomic_fetch_add_explicit(&m->total_requests, 1, memory_order_relaxed);
    if (r->status >= 500 || r->outcome == CAPI_OUTCOME_ERROR) {
        atomic_fetch_add_explicit(&m->server_errors, 1, memory_order_relaxed);
    }
    if (r->outcome == CAPI_OUTCOME_TIMEOUT) {
        atomic_fetch_add_explicit(&m->timeouts, 1, memory_order_relaxed);
    }

    fprintf(stderr,
            "id=%" PRIu64 " method=%.*s path=%.*s status=%d outcome=%s "
            "ms=%" PRIu64 " sent=%zu/%zu arena=%zu err=%s\n",
            r->id,
            (int)r->method.len, r->method.data ? r->method.data : "-",
            (int)r->path.len, r->path.data ? r->path.data : "-",
            r->status, capi_outcome_name(r->outcome),
            r->duration_ms, r->bytes_sent, r->response_bytes,
            r->arena_bytes, capi_error_name(r->error.code));
}

/* During setup: */
app_metrics metrics = {0};
capi_on_finish(app, observe_finish, &metrics);
```

---

## Arena Memory Budget

```c
capi_limits limits = capi_limits_default();
limits.max_arena_bytes = 512 * 1024; /* 512 KiB per request */
if (capi_app_limits(app, limits)) {
    /* handle invalid configuration */
}
```

- **Default:** **1 MiB** (`1048576` bytes). Setting `max_arena_bytes = 0` selects the 1 MiB default; there is no unlimited mode.
- **What counts toward the budget:** Reserved block payloads (minimum 2048 B unless clamped by remaining budget), `max_align_t` alignment padding, and internal `cp_arena` block headers.
  - Because headers and alignment consume space, setting `max_arena_bytes = N` does **not** guarantee a single `capi_alloc(ctx, N)` will fit — allow headroom for block headers.
  - `capi_alloc(ctx, 0)` returns `NULL` without recording an error.
- **What consumes the arena:**
  - `capi_alloc` allocations
  - Response header copies (`capi_set_header`, `capi_add_header`)
  - Decoded query/form keys and values (`capi_query`, `capi_form`, `capi_query_next`, `capi_form_next`; non-matching query/form keys are scanned without allocating)
  - `capi_defer` cleanup records
  - `capi::sqlite` transaction handles and copied text/blob columns
- **What does NOT consume the arena:**
  - Request input buffer (`max_header_bytes + max_body_bytes`)
  - Response body buffer (`max_response_bytes`), including `capi_write` and `capi_printf` (in 0.5.0, `capi_printf` formats directly into the response buffer with zero arena allocation)
  - Response header serialization buffer (`max_header_bytes + 1024`)
  - External `malloc` allocations
- **Error distinction:** Exceeding `max_arena_bytes` records `CAPI_ERROR_MEMORY_LIMIT`, while an OS `malloc` failure records `CAPI_ERROR_OUT_OF_MEMORY` with `system_error = ENOMEM`. Both trigger normal 500 substitution.
- **Observing usage:** Check `report->arena_bytes` in `capi_on_finish` to measure real peak arena reservation per endpoint and tune `max_arena_bytes` accordingly.

---

## Upgrading Notes

### Upgrading From 0.4 to 0.5
- **Rebuild against 0.5 headers/libraries:** Pre-1.0 minor releases use distinct shared-library ABI versions (`SOVERSION 0.5`, `find_package(capi 0.5 CONFIG REQUIRED)`).
- **Live-app freeze enforced:** `capi_route`, `capi_use`, `capi_app_limits`, and `capi_include_router` now return `-1` (and `capi_not_found` is ignored) while any `capi_server` is attached. Configure the entire app before calling `capi_server_listen`.
- **Per-server runtime errors:** Inspect `capi_server_error(server)` after `capi_server_run` fails (instead of `capi_app_error(app)`). `capi_app_error(app)` remains used for setup and `capi_server_listen` errors on an unfrozen app.
- **New APIs available in 0.5.0:**
  - Core: `capi_add_header`, `capi_remove_header`, `capi_utf8_valid`, `CAPI_STR`, `capi_str_from`, `capi_str_caseeq`, `capi_query_next`, `capi_form_next`, `capi_server_error`.
  - SQLite: `capi_sqlite_copy_blob`, `capi_sqlite_use`.
  - Templates: `capi_template_error.line` and `.column`, `CAPI_OBJECT_FROM`, `CAPI_LIST_FROM`.
  - CLI generators: `resource_<name>_router(sqlite3 *db)` alongside `resource_<name>_register`.
- **Signal handling:** Prefer POSIX `sigaction` with `_Atomic(capi_server *)` (matching all 0.5 examples and scaffolds).

### Upgrading From 0.3 to 0.4+
- Include `<capi_async.h>` explicitly when writing custom executor adapters; `<capi.h>` and `<capi_workers.h>` no longer expose raw `capi_async` tokens.
- Input helpers return `capi_input_result` (`FOUND = 1`, `MISSING = 0`, all errors `< 0`). Test named constants or `< 0` rather than `== -1`.
- Initialize `capi_limits` via `capi_limits_default()` plus named field overrides rather than 3-field positional literals.
- Handle results marked `CAPI_NODISCARD`.
- Move final request logging from post-`capi_next` middleware code to `capi_on_finish`.
