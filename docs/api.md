# Core API Reference & Cookbook

The dependency-free core public API lives in [`include/capi.h`](../include/capi.h). Include `<capi.h>` and link `capi::capi` (CMake) or `-lcapi` (`pkg-config --cflags --libs capi`).

Related guides:
- [OpenAPI 3.1 & Swagger UI](openapi.md) — automatic `/openapi.json` schema generation, `/docs` interactive Swagger UI, and `capi_route_doc`
- [Reusable Routers](routers.md) — `capi_router` groups, nested prefixes, and scoped middleware
- [Reliability, Errors & Observability](reliability.md) — `capi_on_error`, `capi_on_finish`, error codes, and arena budgets
- [HTTP Behavior & Operations](http.md) — framing rules, timeouts, deployment, and security
- [SQLite](sqlite.md), [Compiled Templates](templates.md), and [Background Workers & Async](workers.md) — optional libraries

---

## Constants & Macros

| Symbol | Definition / Value | Purpose |
| --- | --- | --- |
| `CAPI_VERSION` | `"0.5.0"` | Framework version string |
| `CAPI_MAX_HEADERS` | `64` | Maximum request header fields and maximum response header fields |
| `CAPI_MAX_PARAMS` | `16` | Maximum route captures (`:param` / `*wild`) per route pattern |
| `CAPI_STR(lit)` | `((capi_str){(lit), sizeof(lit) - 1})` | Compile-time `capi_str` view for a C string literal |
| `CAPI_NODISCARD` | `__attribute__((warn_unused_result))` (GCC/Clang) | Warns if critical return values are ignored |
| `CAPI_PRINTF(f, a)` | `__attribute__((format(printf, f, a)))` (GCC/Clang) | Type-checks `capi_printf` format arguments |

---

## Lifetime, Ownership & Concurrency

| Value | Owner | Valid Until |
| --- | --- | --- |
| `capi_app *` | Caller | `capi_app_free` (free all attached servers first) |
| `capi_router *` | Caller | `capi_router_free` (may be freed immediately after inclusion) |
| `capi_server *` | Caller | `capi_server_free` (never free concurrently with `capi_server_run`) |
| Handler / middleware `void *data` | Application | Last dispatch or server/async cleanup using that registration |
| Request `capi_str` views (`capi_path`, `capi_body`, `capi_header`, `capi_param`, `capi_request_method`) | Connection input buffer | Pipeline and all `capi_defer` cleanups finish |
| `capi_alloc` memory & decoded `capi_query` / `capi_form` values | Request arena | Pipeline and all `capi_defer` cleanups finish |
| `capi_set_state` pointer | Application | Application-defined; arena-backed state is freed with the arena |
| Header strings (`capi_set_header`, `capi_add_header`) | Copied into arena | Caller buffer may be mutated/freed immediately |
| Body bytes (`capi_write`, `capi_printf`, `capi_text`, `capi_html`, `capi_json`) | Copied into response buffer | Caller buffer may be mutated/freed immediately |
| `capi_result.data` (`capi_dispatch`) | Caller | `capi_result_free` |

### Live-App Freeze & Sharing Across Threads

While one or more `capi_server` instances are attached to a `capi_app` (from `capi_server_listen` until `capi_server_free`), app configuration is **frozen**:
- `capi_route`, `capi_use`, `capi_app_limits`, and `capi_include_router` fail cleanly with `-1` without mutating `app` or `app->error`.
- `capi_not_found` is ignored while frozen.
- Configure `capi_on_error` and `capi_on_finish` before calling `capi_server_listen` as well (they do not synchronize against running event loops).

Multiple `capi_server` instances on separate threads may safely share one immutable `capi_app`, provided your handlers, middleware, callbacks, and registration `void *data` are thread-safe. Each server runs on one event-loop thread and stores its own runtime error string (`capi_server_error`).

For asynchronous requests (`capi::workers` or `<capi_async.h>`), request views and arena allocations stay pinned until work completes and `capi_defer` cleanups finish, even after client disconnect or timeout cancellation. See [Worker Ownership Rules](workers.md#ownership-and-execution-order).

---

## String Views & Helpers

`capi_str` is an explicit-length, non-owning byte view:

```c
typedef struct {
    const char *data;
    size_t len;
} capi_str;
```

Views are **not** guaranteed to be NUL-terminated and may contain embedded NUL bytes (`'\0'`). Never pass a `capi_str.data` directly to `strlen()` or `printf("%s", ...)`. Use `%.*s` with an `int` length for text, or `capi_write` for arbitrary bytes.

| Function / Macro | Signature | Behavior |
| --- | --- | --- |
| `CAPI_STR` | `CAPI_STR("literal")` | Creates a `capi_str` from a string literal at compile time |
| `capi_str_from` | `capi_str capi_str_from(const char *text)` | Wraps a C string via `strlen`; returns `{NULL, 0}` if `text == NULL` |
| `capi_str_eq` | `bool capi_str_eq(capi_str value, const char *text)` | Exact byte equality; returns `false` if `text == NULL`; returns `true` when both have length 0 |
| `capi_str_caseeq` | `bool capi_str_caseeq(capi_str value, const char *text)` | ASCII case-insensitive equality (`A-Z` folded to `a-z`); returns `false` if `text == NULL` |
| `capi_utf8_valid` | `bool capi_utf8_valid(capi_str string)` | RFC 3629 UTF-8 validation (rejects overlongs, UTF-16 surrogates, `> U+10FFFF`, truncated sequences, and `{NULL, >0}`; empty `{NULL, 0}` is valid) |

### Example: Inspecting Headers and Validating UTF-8

```c
static void check_payload(capi_ctx *ctx) {
    capi_str accept = capi_header(ctx, "Accept");
    capi_str mode = capi_header(ctx, "X-Mode");
    capi_str body = capi_body(ctx);

    if (capi_str_caseeq(mode, "strict") && !capi_utf8_valid(body)) {
        capi_text(ctx, 400, "Body must be valid UTF-8\n");
        return;
    }

    capi_str greeting = CAPI_STR("accepted");
    if (capi_str_eq(accept, "application/json")) {
        capi_json(ctx, 200, "{\"status\":");
        capi_json_string(ctx, greeting);
        capi_write(ctx, "}", 1);
        return;
    }

    capi_str dynamic = capi_str_from("OK\n");
    capi_set_header(ctx, "Content-Type", "text/plain; charset=utf-8");
    capi_write(ctx, dynamic.data, dynamic.len);
}
```

---

## Application Setup & Limits

```c
typedef struct {
    size_t max_header_bytes;    /* default: 16 KiB (valid: 128 B .. 1 MiB) */
    size_t max_body_bytes;      /* default: 1 MiB  (valid: 0 .. SIZE_MAX - max_header_bytes) */
    size_t max_response_bytes;  /* default: 8 MiB  (valid: 1 .. SIZE_MAX - max_header_bytes - 1024) */
    size_t max_arena_bytes;     /* default: 1 MiB  (0 selects default 1 MiB) */
} capi_limits;

capi_limits capi_limits_default(void);
CAPI_NODISCARD capi_app *capi_app_new(void);
void capi_app_free(capi_app *app);
CAPI_NODISCARD int capi_app_limits(capi_app *app, capi_limits limits);
const char *capi_app_error(const capi_app *app);
```

- `capi_app_new()` allocates an app initialized with `capi_limits_default()`; returns `NULL` on OOM.
- `capi_app_limits()` validates bounds and updates limits before serving. Returns `0` on success, `-1` on invalid limits or if the app is frozen.
  - Note: `max_body_bytes = 0` allows empty request bodies only. Setting `max_arena_bytes = 0` selects the 1 MiB default (there is no unlimited setting). Setting a tiny nonzero `max_arena_bytes` smaller than the internal block header (~32 bytes) will be accepted by `capi_app_limits` and then fail every `capi_alloc` with `CAPI_ERROR_MEMORY_LIMIT`.
  - Keep `max_response_bytes` large enough for built-in error bodies (at least 64 bytes); an artificially tiny `max_response_bytes` can cause built-in 4xx bodies to exceed the response limit and substitute a 500.
- `capi_app_error(app)` returns the last setup error string (up to 159 chars), `""` if none, or `"null app"` if `app == NULL`.
- `capi_app_free(app)` is NULL-safe; always call `capi_server_free` on all attached servers before freeing `app`.

### Example: Configuring Custom Limits

```c
capi_app *app = capi_app_new();
if (!app) return 1;

capi_limits limits = capi_limits_default();
limits.max_header_bytes = 8 * 1024;       /* 8 KiB headers */
limits.max_body_bytes = 64 * 1024;        /* 64 KiB request body */
limits.max_response_bytes = 2 * 1024 * 1024; /* 2 MiB response body */
limits.max_arena_bytes = 256 * 1024;      /* 256 KiB request arena */

if (capi_app_limits(app, limits)) {
    fprintf(stderr, "invalid limits: %s\n", capi_app_error(app));
    capi_app_free(app);
    return 1;
}
```

---

## Routing

```c
typedef enum {
    CAPI_GET, CAPI_POST, CAPI_PUT, CAPI_PATCH, CAPI_DELETE,
    CAPI_HEAD, CAPI_OPTIONS, CAPI_ANY
} capi_method;

CAPI_NODISCARD int capi_route(capi_app *app, capi_method method, const char *path,
                              capi_handler handler, void *data);
void capi_not_found(capi_app *app, capi_handler handler, void *data);
```

### Pattern Syntax & Rules

| Pattern | Matches | Does Not Match | Capture |
| --- | --- | --- | --- |
| `/` | `/` | `/a` | None |
| `/users/new` | `/users/new` | `/users/new/`, `/Users/new` | None |
| `/users/:id` | `/users/42`, `/users/a%2Fb` | `/users/`, `/users/42/edit` | `capi_param(ctx, "id")` |
| `/files/*rest` | `/files/`, `/files/a/b.txt` | `/files` | `capi_param(ctx, "rest")` (empty for `/files/`) |
| `/*rest` | `/`, `/anything/here` | — | `capi_param(ctx, "rest")` (empty for `/`) |

Rules and limits:
- **Case-sensitive, exact slashes:** `/users` and `/users/` are distinct routes. Repeated interior slashes (`//`) are rejected in route patterns.
- **No URL decoding or normalization during routing:** `%2F` stays `%2F` inside a single segment and never splits segments.
- **Precedence with backtracking:** At every segment, **literal > `:param` > `*wildcard`**, regardless of registration order. If a literal branch fails deeper in the path, matching backtracks to `:param` and then `*wildcard`.
- **Duplicate shape rejection:** Registering `/users/:a` and `/users/:b` for the same method is a duplicate-route error. Different HTTP methods on the same shape may use different parameter names.
- **Pattern limits:** At most **4096 bytes**, **128 segments**, and **16 (`CAPI_MAX_PARAMS`) captures**. Capture names must match `[A-Za-z0-9_]+` and be unique within a pattern. Wildcards (`*name`) must be the final segment with no trailing slash.
- **Method dispatch & automatic responses:**
  - Dedicated method wins over `CAPI_ANY`.
  - `HEAD` tries `CAPI_HEAD` → `CAPI_GET` → `CAPI_ANY`; body bytes are suppressed on the wire while `Content-Length` reports the generated body size.
  - Matched path with no `OPTIONS` or `CAPI_ANY` handler gets an automatic **204 No Content** with an `Allow` header listing all valid methods (including `HEAD` if `GET` is registered, and `OPTIONS`).
  - Matched path with another unsupported method gets **405 Method Not Allowed** with an `Allow` header.
  - Unmatched path calls the `capi_not_found` handler if set (pass `handler = NULL` to restore the default plain-text 404).

### Example: Literal, Parameter, Wildcard, `CAPI_ANY`, and Custom 404

```c
static void get_new_form(capi_ctx *ctx) {
    /* Literal /users/new beats /users/:id regardless of registration order. */
    capi_text(ctx, 200, "new user form\n");
}

static void get_user(capi_ctx *ctx) {
    capi_str id = capi_param(ctx, "id");
    capi_json(ctx, 200, "{\"id\":");
    capi_json_string(ctx, id);
    capi_write(ctx, "}", 1);
}

static void serve_asset(capi_ctx *ctx) {
    capi_str rest = capi_param(ctx, "rest");
    /* NOTE: rest is raw URL bytes; always validate before mapping to storage! */
    capi_json(ctx, 200, "{\"asset\":");
    capi_json_string(ctx, rest);
    capi_write(ctx, "}", 1);
}

static void catch_method(capi_ctx *ctx) {
    capi_str method = capi_request_method(ctx);
    capi_json(ctx, 200, "{\"method\":");
    capi_json_string(ctx, method);
    capi_write(ctx, "}", 1);
}

static void custom_404(capi_ctx *ctx) {
    capi_json(ctx, 404, "{\"error\":\"not found\"}");
}

/* During setup: */
if (capi_route(app, CAPI_GET, "/users/:id", get_user, NULL) ||
    capi_route(app, CAPI_GET, "/users/new", get_new_form, NULL) ||
    capi_route(app, CAPI_GET, "/assets/*rest", serve_asset, NULL) ||
    capi_route(app, CAPI_ANY, "/debug", catch_method, NULL)) {
    fprintf(stderr, "route error: %s\n", capi_app_error(app));
    return 1;
}
capi_not_found(app, custom_404, NULL);
```

For organizing routes into reusable modules with scoped middleware, see [Reusable Routers](routers.md).

---

## Middleware, State, Arena & Deferred Cleanup

```c
CAPI_NODISCARD int capi_use(capi_app *app, const char *prefix,
                            capi_handler middleware, void *data);
void capi_next(capi_ctx *ctx);
void *capi_data(const capi_ctx *ctx);
void capi_set_state(capi_ctx *ctx, void *state);
void *capi_state(const capi_ctx *ctx);
void *capi_alloc(capi_ctx *ctx, size_t bytes);

typedef void (*capi_cleanup_fn)(void *data);
CAPI_NODISCARD int capi_defer(capi_ctx *ctx, capi_cleanup_fn cleanup, void *data);

void capi_fail(capi_ctx *ctx);
void capi_fail_with(capi_ctx *ctx, capi_error_code code, const char *operation);
```

### Middleware Rules

- App middleware runs in registration order before **all** terminal handlers, including `capi_not_found`, default 404, 405, and automatic `OPTIONS` (but never for HTTP parse errors).
- Prefixes are **segment-aligned**: `"/api"` matches `"/api"`, `"/api/"`, and `"/api/users"`, but **not** `"/apix"`. Trailing slashes are stripped (e.g., `"/api/"` becomes `"/api"`; `"/"` matches every request). Up to **128** app middleware registrations are allowed.
- Call `capi_next(ctx)` at most once per middleware invocation; extra calls in the same frame are ignored. Return without calling `capi_next` to short-circuit. Calling `capi_next` in an endpoint handler is a no-op.
- `capi_data(ctx)` returns the `void *data` pointer passed when the currently executing middleware or handler was registered, and is automatically restored when `capi_next` unwinds.
- Code after `capi_next(ctx)` runs on the way out **synchronously** — before background worker completion and before failure 500 substitution. Use it for headers; use `capi_on_finish` for final logging and metrics.

### Request State, Arena Allocation & `capi_defer`

- `capi_alloc(ctx, bytes)` allocates `max_align_t`-aligned, zeroed memory from the request arena. `capi_alloc(ctx, 0)` returns `NULL` without error. Exceeding `max_arena_bytes` records `CAPI_ERROR_MEMORY_LIMIT`, returns `NULL`, and taints the response for 500 substitution.
- `capi_set_state` / `capi_state` store and retrieve an application-owned pointer across middleware and handlers for the current request.
- `capi_defer(ctx, cleanup, data)` schedules `cleanup(data)` to run **once in LIFO order** after the entire pipeline (and any async completion) finishes, while request views and arena memory are still valid.
  - Runs even on short-circuits, failed responses, and cancelled async requests.
  - Returns `0` on success, `-1` on invalid arguments (`CAPI_ERROR_ARGUMENT`) or arena failure (caller still owns the resource and must release it immediately if `capi_defer` fails).
- `capi_fail(ctx)` marks the request failed (`CAPI_ERROR_APPLICATION`, `"capi_fail"`) so finalization substitutes a clean `500 Internal Server Error` and closes the connection. `capi_fail_with(ctx, code, operation)` records a specific `capi_error_code` and bounded operation label (up to 63 bytes).

### Example: Auth Middleware, Request State, and `capi_defer` Resource Cleanup

```c
#include <capi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    capi_str user;
    uint64_t req_id;
} req_auth;

static void auth_middleware(capi_ctx *ctx) {
    const char *expected_token = capi_data(ctx);
    capi_str auth = capi_header(ctx, "Authorization");
    if (!capi_str_eq(auth, expected_token)) {
        capi_set_header(ctx, "WWW-Authenticate", "Bearer");
        capi_json(ctx, 401, "{\"error\":\"unauthorized\"}");
        return; /* short-circuit without calling capi_next */
    }

    req_auth *state = capi_alloc(ctx, sizeof(*state));
    if (!state) return; /* arena failure already taints response -> 500 */
    state->user = CAPI_STR("service-account");
    state->req_id = capi_request_id(ctx);
    capi_set_state(ctx, state);

    capi_next(ctx);

    /* Runs on unwind before serialization: */
    capi_set_header(ctx, "Cache-Control", "no-store");
}

static void free_heap_buf(void *ptr) {
    free(ptr);
}

static void generate_report(capi_ctx *ctx) {
    const req_auth *state = capi_state(ctx);

    /* Non-arena heap resource owned until request ends: */
    char *scratch = malloc(4096);
    if (!scratch) {
        capi_fail_with(ctx, CAPI_ERROR_OUT_OF_MEMORY, "report_scratch");
        return;
    }
    if (capi_defer(ctx, free_heap_buf, scratch) != 0) {
        /* Registration failed: caller still owns scratch! */
        free(scratch);
        return;
    }

    int n = snprintf(scratch, 4096, "Report for %.*s (req #%" PRIu64 ")\n",
                     (int)state->user.len, state->user.data, state->req_id);
    if (n < 0 || (size_t)n >= 4096) {
        capi_fail_with(ctx, CAPI_ERROR_FORMAT, "report_format");
        return;
    }
    capi_set_header(ctx, "Content-Type", "text/plain; charset=utf-8");
    capi_write(ctx, scratch, (size_t)n);
    /* free_heap_buf(scratch) runs automatically after pipeline unwinds. */
}
```

---

## Reading Requests & Typed Input Parsing

### Raw Accessors (Zero Allocation)

```c
capi_str capi_request_method(const capi_ctx *ctx);
capi_str capi_path(const capi_ctx *ctx);                /* raw path, query excluded */
capi_str capi_body(const capi_ctx *ctx);                /* complete buffered body */
capi_str capi_header(const capi_ctx *ctx, const char *name); /* case-insensitive, first match */
capi_str capi_param(const capi_ctx *ctx, const char *name);  /* raw route capture */
```

All five return `{NULL, 0}` if `ctx` is `NULL` or the requested header/parameter is absent.

### Decoded Query/Form Lookup, Iteration & Checked Integers

```c
typedef enum {
    CAPI_INPUT_FOUND        =  1,
    CAPI_INPUT_MISSING      =  0,
    CAPI_INPUT_ENCODING     = -1,
    CAPI_INPUT_CONTENT_TYPE = -2,
    CAPI_INPUT_RANGE        = -3,
    CAPI_INPUT_NO_MEMORY    = -4,
    CAPI_INPUT_VALUE        = -5,
    CAPI_INPUT_ARGUMENT     = -6
} capi_input_result;

typedef struct { size_t offset; } capi_cursor;

CAPI_NODISCARD capi_input_result capi_query(capi_ctx *ctx, const char *name, capi_str *value);
CAPI_NODISCARD capi_input_result capi_form(capi_ctx *ctx, const char *name, capi_str *value);
CAPI_NODISCARD capi_input_result capi_query_next(capi_ctx *ctx, capi_cursor *cursor,
                                                 capi_str *name, capi_str *value);
CAPI_NODISCARD capi_input_result capi_form_next(capi_ctx *ctx, capi_cursor *cursor,
                                                capi_str *name, capi_str *value);

CAPI_NODISCARD capi_input_result capi_str_i64(capi_str input, int64_t minimum, int64_t maximum, int64_t *value);
CAPI_NODISCARD capi_input_result capi_param_i64(capi_ctx *ctx, const char *name, int64_t minimum, int64_t maximum, int64_t *value);
CAPI_NODISCARD capi_input_result capi_query_i64(capi_ctx *ctx, const char *name, int64_t minimum, int64_t maximum, int64_t *value);
CAPI_NODISCARD capi_input_result capi_form_i64(capi_ctx *ctx, const char *name, int64_t minimum, int64_t maximum, int64_t *value);

const char *capi_input_name(capi_input_result result);
```

Key semantics:
- **Every failure is negative (`< 0`).** Input errors alone do **not** mark the response failed — except `CAPI_INPUT_NO_MEMORY`, where `capi_alloc` has already tainted the response for 500 substitution.
- **Output zeroing:** String helpers reset `*value` (and `*name`) to `{NULL, 0}` on non-`FOUND` results. Integer helpers set `*value = 0` on every non-`FOUND` result.
- **Percent decoding:** `%XX` hex escapes are decoded and `+` becomes `' '`. Decoded strings are allocated in the request arena with a trailing NUL byte (while preserving embedded NULs in `len`). Unrelated values are skipped without allocating during `capi_query` / `capi_form`.
- **Form Content-Type:** `capi_form`, `capi_form_next`, and `capi_form_i64` require `Content-Type: application/x-www-form-urlencoded` (case-insensitive; parameters like `; charset=UTF-8` are accepted). Any other or missing `Content-Type` returns `CAPI_INPUT_CONTENT_TYPE` (typically mapped to HTTP `415`). Multipart forms are not supported.
- **Cursors (`capi_query_next` / `capi_form_next`):** Start with `capi_cursor cur = {0};`. Returns `CAPI_INPUT_FOUND` for each pair and `CAPI_INPUT_MISSING` at end of input. Trailing `&` does not yield an empty pair. On `CAPI_INPUT_ENCODING` or `CAPI_INPUT_NO_MEMORY`, `cursor->offset` does not advance.
- **Strict integer rules (`capi_*_i64`):** Accepts optional `+`/`-` followed by ASCII digits (`0-9`), including leading zeroes and `INT64_MIN`. Rejects whitespace, hex (`0x`), floats, trailing characters, and embedded NULs (`CAPI_INPUT_VALUE`). Bounds `[minimum, maximum]` are inclusive; overflow or out-of-bounds returns `CAPI_INPUT_RANGE`. Note: in query/form strings, `+` decodes to a space, so a literal plus sign must be sent as `%2B`. Path parameters are raw (`%31` is not decoded to `1`).

### Example: Single-Value Query, Checked Pagination, and Multi-Value Cursor Iteration

```c
static void search_items(capi_ctx *ctx) {
    /* 1. Optional bounded integer with default: ?limit=20 */
    int64_t limit = 20;
    capi_input_result lr = capi_query_i64(ctx, "limit", 1, 100, &limit);
    if (lr == CAPI_INPUT_NO_MEMORY) return;
    if (lr == CAPI_INPUT_MISSING) {
        limit = 20;
    } else if (lr != CAPI_INPUT_FOUND) {
        capi_json(ctx, 400, "{\"error\":\"limit must be 1..100\"}");
        return;
    }

    /* 2. Iterate all ?tag=a&tag=b pairs with capi_query_next: */
    capi_cursor cur = {0};
    capi_str key, val;
    size_t tag_count = 0;

    capi_json(ctx, 200, "{\"limit\":");
    capi_printf(ctx, "%" PRId64 ",\"tags\":[", limit);
    for (;;) {
        capi_input_result r = capi_query_next(ctx, &cur, &key, &val);
        if (r == CAPI_INPUT_MISSING) break;
        if (r == CAPI_INPUT_NO_MEMORY) return;
        if (r < 0) {
            capi_json(ctx, 400, "{\"error\":\"malformed query\"}");
            return;
        }
        if (capi_str_eq(key, "tag")) {
            if (tag_count++ > 0) capi_write(ctx, ",", 1);
            capi_json_string(ctx, val);
        }
    }
    capi_write(ctx, "]}", 2);
}
```

### Example: Form Decoding (`capi_form`, `capi_form_i64`, `capi_form_next`)

```c
static void submit_order(capi_ctx *ctx) {
    capi_str sku;
    capi_input_result sr = capi_form(ctx, "sku", &sku);
    if (sr == CAPI_INPUT_NO_MEMORY) return;
    if (sr == CAPI_INPUT_CONTENT_TYPE) {
        capi_text(ctx, 415, "Expected application/x-www-form-urlencoded\n");
        return;
    }
    if (sr == CAPI_INPUT_ENCODING) {
        capi_text(ctx, 400, "Malformed form encoding\n");
        return;
    }
    if (sr != CAPI_INPUT_FOUND || sku.len == 0 || !capi_utf8_valid(sku)) {
        capi_text(ctx, 422, "Missing or invalid sku\n");
        return;
    }

    int64_t qty = 0;
    capi_input_result qr = capi_form_i64(ctx, "qty", 1, 999, &qty);
    if (qr == CAPI_INPUT_NO_MEMORY) return;
    if (qr != CAPI_INPUT_FOUND) {
        capi_printf(ctx, "Invalid qty (%s)\n", capi_input_name(qr));
        capi_status(ctx, 422);
        return;
    }

    /* Strict unknown-field check using capi_form_next: */
    capi_cursor cur = {0};
    capi_str k, v;
    capi_input_result nr;
    while ((nr = capi_form_next(ctx, &cur, &k, &v)) == CAPI_INPUT_FOUND) {
        if (!capi_str_eq(k, "sku") && !capi_str_eq(k, "qty")) {
            capi_text(ctx, 422, "Unexpected form field\n");
            return;
        }
    }
    if (nr == CAPI_INPUT_NO_MEMORY) return;
    if (nr < 0) { capi_text(ctx, 400, "Malformed form\n"); return; }

    capi_json(ctx, 201, "{\"sku\":");
    capi_json_string(ctx, sku);
    capi_printf(ctx, ",\"qty\":%" PRId64 "}", qty);
}
```

### Example: Parsing an Arbitrary String With `capi_str_i64`

```c
static void parse_header_port(capi_ctx *ctx) {
    capi_str raw = capi_header(ctx, "X-Target-Port");
    int64_t port = 0;
    capi_input_result rc = capi_str_i64(raw, 1, 65535, &port);
    if (rc != CAPI_INPUT_FOUND) {
        capi_text(ctx, 400, "Invalid X-Target-Port header\n");
        return;
    }
    capi_json(ctx, 200, "");
    capi_printf(ctx, "{\"port\":%" PRId64 "}", port);
}
```

---

## Writing Responses

```c
void capi_status(capi_ctx *ctx, int status);
int capi_response_status(const capi_ctx *ctx);

int capi_set_header(capi_ctx *ctx, const char *name, const char *value);
int capi_add_header(capi_ctx *ctx, const char *name, const char *value);
void capi_remove_header(capi_ctx *ctx, const char *name);

int capi_write(capi_ctx *ctx, const void *bytes, size_t len);
int capi_printf(capi_ctx *ctx, const char *format, ...) CAPI_PRINTF(2, 3);

int capi_text(capi_ctx *ctx, int status, const char *text);
int capi_html(capi_ctx *ctx, int status, const char *html);
int capi_json(capi_ctx *ctx, int status, const char *json);
int capi_json_string(capi_ctx *ctx, capi_str string);
int capi_redirect(capi_ctx *ctx, int status, const char *location);
```

### Semantics & Rules

- **Status (`capi_status`, `capi_response_status`):** Default status is `200`. Valid statuses are `200–599`; out-of-range values fail the request (`CAPI_ERROR_STATUS`). `capi_response_status(ctx)` returns the currently set status (or `0` if `ctx == NULL`).
- **Headers (`capi_set_header`, `capi_add_header`, `capi_remove_header`):**
  - Both `name` and `value` are copied into the request arena.
  - `capi_set_header` replaces the first matching field (case-insensitive) and compacts out any duplicates previously added with `capi_add_header`.
  - `capi_add_header` appends a new field without removing existing fields of the same name (for example, multiple `Set-Cookie` or `Link` headers).
  - `capi_remove_header` removes all matching fields case-insensitively while preserving the order of remaining headers.
  - Up to **64 (`CAPI_MAX_HEADERS`)** response headers are permitted, and their combined serialized byte budget must fit within `max_header_bytes`.
  - Invalid header tokens or control bytes (`< 32` except `\t`, or `127`) fail with `CAPI_ERROR_HEADER` (preventing CRLF header injection).
  - Reserved framing headers (`Content-Length`, `Connection`, `Transfer-Encoding`, `Trailer`, `Upgrade`) are rejected with `CAPI_ERROR_RESERVED_HEADER`.
  - `Date` is generated automatically (using a per-second cached RFC 7231 string) unless the application sets its own `Date` header.
- **Body writers (`capi_write`, `capi_printf`):**
  - Append bytes directly to the response buffer (`max_response_bytes` limit).
  - `capi_printf` formats directly into the response buffer without consuming request-arena memory; format strings must be trusted.
- **Convenience helpers (`capi_text`, `capi_html`, `capi_json`):**
  - Set `status`, set `Content-Type` (`text/plain; charset=utf-8`, `text/html; charset=utf-8`, or `application/json; charset=utf-8`), **clear any existing body**, preserve other headers, and write `body` (`NULL` writes 0 bytes).
- **JSON escaping (`capi_json_string`):**
  - Validates UTF-8 (`CAPI_ERROR_UTF8` on invalid bytes), wraps the value in `"..."`, and escapes `"`, `\`, and all ASCII control bytes `< 0x20` as `\u00xx`.
- **Redirects (`capi_redirect`):**
  - Accepts `300–399` excluding `304` (`CAPI_ERROR_STATUS` otherwise), clears the body, and sets the `Location` header.
- **Automatic failure substitution:**
  - Response writer/header errors taint `ctx` so finalization replaces the response with a clean `500 Internal Server Error` and closes the connection, even if your handler ignores their return value.
- **Bodyless statuses:** `204` and `304` omit both body and `Content-Length`; `205` emits `Content-Length: 0` with no body; `HEAD` emits the generated body's `Content-Length` with no body bytes.

### Example: Multiple `Set-Cookie` Headers, `capi_remove_header`, Status Inspection & Redirect

```c
static void login(capi_ctx *ctx) {
    /* Add multiple headers with the same name: */
    capi_add_header(ctx, "Set-Cookie", "session=abc123; Path=/; HttpOnly; SameSite=Lax");
    capi_add_header(ctx, "Set-Cookie", "theme=dark; Path=/; SameSite=Lax");

    /* Set a provisional header, then remove it if not needed: */
    capi_set_header(ctx, "X-Debug-Hint", "provisional");
    capi_remove_header(ctx, "X-Debug-Hint");

    capi_redirect(ctx, 303, "/dashboard");
}

static void add_etag_on_200(capi_ctx *ctx) {
    capi_next(ctx);
    /* Inspect the handler's chosen status during middleware unwind: */
    if (capi_response_status(ctx) == 200) {
        capi_set_header(ctx, "Cache-Control", "public, max-age=60");
    }
}
```

### Example: Building Safe Nested JSON Objects

```c
static void user_profile(capi_ctx *ctx) {
    capi_str name = CAPI_STR("Ada \"The Enchantress\" Lovelace");
    capi_str bio  = CAPI_STR("Line 1\nLine 2\tTabbed");

    capi_json(ctx, 200, "{\"name\":");
    capi_json_string(ctx, name);
    capi_write(ctx, ",\"bio\":", 7);
    capi_json_string(ctx, bio);
    capi_printf(ctx, ",\"active\":true,\"id\":%d}", 42);
}
```

---

## Socket-Free Dispatch (`capi_dispatch`)

```c
typedef struct {
    char *data;      /* owned wire HTTP response (not NUL-terminated) */
    size_t len;      /* length of data in bytes */
    size_t consumed; /* bytes consumed from the request buffer */
    bool close;      /* true if connection should close after this response */
} capi_result;

CAPI_NODISCARD int capi_dispatch(capi_app *app, const void *request, size_t len, capi_result *result);
void capi_result_free(capi_result *result);
```

Return values:
- `1`: One complete request was parsed (including HTTP 4xx/5xx parse error responses). `result->data` contains the complete wire HTTP response; free it with `capi_result_free(&result)`. `result->consumed` may be less than `len` when pipelined requests are present; on fatal parse errors, `result->consumed == len` and `result->close == true`.
- `0`: Request is incomplete (more bytes needed). No `capi_on_finish` event is emitted.
- `-1`: Invalid API arguments (`!app || !request || !result`) or unrecoverable serialization/allocation failure.

### Example: Testing Pipelined Requests Without Sockets

```c
static void test_pipelined(capi_app *app) {
    const char wire[] =
        "GET /first HTTP/1.1\r\nHost: test\r\n\r\n"
        "GET /second HTTP/1.1\r\nHost: test\r\nConnection: close\r\n\r\n";
    size_t offset = 0;
    size_t total = sizeof(wire) - 1;
    int responses = 0;

    while (offset < total) {
        capi_result res;
        int rc = capi_dispatch(app, wire + offset, total - offset, &res);
        assert(rc == 1);
        offset += res.consumed;
        responses++;
        if (responses == 1) assert(!res.close);
        if (responses == 2) assert(res.close);
        capi_result_free(&res);
    }
    assert(responses == 2);
}
```

---

## Server Lifecycle & Options

```c
typedef struct {
    const char *host;             /* NULL: "127.0.0.1" (IPv4, IPv6, or hostname) */
    uint16_t port;                /* 0: OS selects an ephemeral port */
    size_t max_connections;       /* 0: 4096 (maximum: 65536) */
    uint32_t idle_timeout_ms;     /* 0: 15000 ms */
    uint32_t request_timeout_ms;  /* 0: 30000 ms (total receive deadline) */
    uint32_t shutdown_timeout_ms; /* 0: 5000 ms (queued response drain deadline) */
    uint32_t async_timeout_ms;    /* 0: 30000 ms (total async request deadline) */
} capi_server_options;

CAPI_NODISCARD capi_server *capi_server_listen(capi_app *app, capi_server_options options);
uint16_t capi_server_port(const capi_server *server);
const char *capi_server_error(const capi_server *server);
CAPI_NODISCARD int capi_server_run(capi_server *server);
void capi_server_stop(capi_server *server);
void capi_server_free(capi_server *server);
const char *capi_server_backend(void);
```

- **`capi_server_listen`**: Resolves `host` via `getaddrinfo` (`AF_UNSPEC`), binds with `SO_REUSEADDR`, listens with backlog `1024`, attaches to `app` (freezing it), and returns the server handle. On failure, sets `errno`, records the message in `capi_app_error(app)` (if `app` is not already frozen by another server), and returns `NULL`.
  - Use `"::1"` or `"::"` for IPv6 loopback/wildcard; `"0.0.0.0"` for all IPv4 interfaces.
- **`capi_server_port`**: Returns the actual bound port (especially useful when `.port = 0`). Returns `0` if `server == NULL`.
- **`capi_server_error`**: Returns the server's runtime error message (up to 159 chars), `""` if none, or `"null server"` if `server == NULL`. Safe to read per server even when sharing one `capi_app` across threads.
- **`capi_server_run`**: Blocks on the event loop until `capi_server_stop` is called or an unrecoverable reactor error occurs. Returns `0` on clean stop, `-1` on error (check `capi_server_error(server)`). A stopped server cannot be restarted.
- **`capi_server_stop`**: Async-signal-safe, thread-safe, and NULL-safe. Wakes the reactor via its internal pipe, closes the listener and idle/incomplete connections, drains queued responses up to `shutdown_timeout_ms`, cancels pending async work, and waits for all async producers and cleanups before `capi_server_run` returns.
- **`capi_server_free`**: NULL-safe. Closes any remaining connections, detaches from `app` (unfreezing `app` once the last server is freed), and frees server resources. Never call concurrently with `capi_server_run`.
- **`capi_server_backend`**: Returns `"epoll"`, `"kqueue"`, or `"poll"`.

### Example: Ephemeral Port, IPv6 Loopback, and Runtime Diagnostics

```c
capi_server *srv = capi_server_listen(app, (capi_server_options){
    .host = "::1",
    .port = 0,
    .max_connections = 1024,
    .idle_timeout_ms = 10000,
    .request_timeout_ms = 15000,
    .shutdown_timeout_ms = 3000,
    .async_timeout_ms = 20000,
});
if (!srv) {
    fprintf(stderr, "listen failed: %s\n", capi_app_error(app));
    capi_app_free(app);
    return 1;
}
printf("Bound http://[::1]:%u on %s\n",
       (unsigned)capi_server_port(srv), capi_server_backend());

int rc = capi_server_run(srv);
if (rc != 0) {
    fprintf(stderr, "loop error: %s\n", capi_server_error(srv));
}
capi_server_free(srv);
capi_app_free(app);
```
