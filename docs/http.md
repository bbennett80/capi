# HTTP Behavior, Security & Operations

`capi` is a strict, buffered HTTP/1.0 and HTTP/1.1 origin server. Run it directly on loopback for local tools or behind a TLS-terminating reverse proxy in production.

---

## HTTP/1 Framing & Validation Rules

`src/http.c` parses requests strictly from read-only views without mutating input bytes. Invalid requests never enter middleware or handlers; capi writes the error response directly and closes the connection so trailing unread bytes cannot be misinterpreted as another request.

| Input / Condition | Status | Connection | Notes |
| --- | --- | --- | --- |
| HTTP/1.1 origin-form target (`/path?query`) | Accepted | Persistent (default) | Requires exactly one non-empty `Host` header (no spaces/commas/control chars) |
| HTTP/1.0 origin-form target | Accepted | Closes unless `Connection: keep-alive` | `Host` header optional |
| Absolute-form (`http://...`), `CONNECT` authority-form, `OPTIONS *`, or target containing `#`, spaces, or control bytes | `400` | Closes | Only origin-form targets starting with `/` are accepted |
| Unrecognized 8-byte HTTP version (e.g., `HTTP/2.0`, `HTTP/1.2`) | `505` | Closes | Non-8-byte version tokens (e.g., `HTTP/2`, `HTTP/1.10`) return `400` |
| Duplicate `Host` or duplicate `Content-Length` (even identical values) | `400` | Closes | Prevents HTTP request smuggling |
| `Transfer-Encoding` combined with `Content-Length` | `400` | Closes | Ambiguous framing rejected |
| `Transfer-Encoding` alone (e.g., `chunked`) | `501` | Closes | Chunked request bodies are not implemented |
| Any `Expect` header (e.g., `Expect: 100-continue`) | `417` | Closes | Rejected immediately after headers without waiting for body |
| `Content-Length` > `max_body_bytes` or overflowing `SIZE_MAX` | `413` | Closes | Non-digit `Content-Length` returns `400` |
| Headers exceeding `max_header_bytes`, > 64 (`CAPI_MAX_HEADERS`) fields, or empty line inside headers | `431` | Closes | `max_header_bytes` includes request line and `\r\n\r\n` terminator |
| Bare LF without CR, obsolete header folding, invalid header token, or control bytes (`< 32` except `\t`, or `127`) in header values | `400` / `431` / timeout | Closes | Incomplete framing without `\r\n\r\n` closes at header limit (`431`) or deadline |
| CR/LF or control bytes in response headers, or setting reserved framing headers | `500` | Closes | Clean error substitution; original error delivered to `capi_on_error` |

### Header & Connection Semantics
- **Duplicate ordinary request headers:** Retained in order; `capi_header(ctx, name)` returns the first case-insensitive match with leading/trailing OWS (`SP`/`HTAB`) trimmed.
- **`Connection` header tokens:** Comma-delimited tokens are combined across all `Connection` fields; `close` always overrides `keep-alive`.
- **Response framing ownership:** capi always computes exact `Content-Length` before sending and forbids application writes to `Content-Length`, `Connection`, `Transfer-Encoding`, `Trailer`, and `Upgrade`.
- **Automatic `Date`:** Generated in RFC 7231 format using a per-thread cached string refreshed at most once per wall-clock second, unless the application explicitly sets a `Date` header.
- **No path normalization or proxy trust:** Percent-escapes stay encoded during routing; `..` segments are not normalized; `Forwarded` and `X-Forwarded-*` headers are never interpreted automatically.

---

## Concurrency, Memory & I/O Behavior

- **Single-threaded event loop:** One thread accepts connections (`listen` backlog 1024), drives level-triggered nonblocking sockets (`epoll` on Linux, 64-bit `kqueue` on macOS/BSD, `poll` fallback or `-DCAPI_FORCE_POLL=ON`), runs handlers/completions, and sweeps deadlines every ~50 ms.
- **Ordered pipelining:** Requests on a single connection execute strictly sequentially; pipelined responses preserve request order. A pipelined request starts its receive deadline when the preceding response drains and it becomes the current request.
- **Fairness budgets:** Each reactor event processes at most `64 KiB` (`CP_BUDGET`) of reads or writes per connection and at most `128` (`CP_BATCH`) accepts, reactor events, or async completions per turn so one busy socket cannot starve others.
- **Zero-copy body transmission & optimistic writes:** Response headers serialize into a small `head` buffer, while the body stays in `body` and is transmitted together via vectored I/O (`sendmsg(..., MSG_NOSIGNAL)` or `writev` with `SO_NOSIGPIPE`). An optimistic nonblocking write attempts to drain immediately before arming write readiness in the reactor.
- **Per-connection memory & shrinking:**
  - `max_connections` (default `4096`, cap `65536`) preallocates lightweight connection slot metadata only — not body buffers. At capacity, newly accepted sockets close immediately.
  - Peak memory per active connection is bounded by `max_header_bytes + max_body_bytes` (input) + `max_response_bytes + max_header_bytes + 1024` (output) + `max_arena_bytes` (request arena).
  - Buffers reuse across keep-alive requests and automatically shrink (free back to the OS) when returning to idle keep-alive above `64 KiB` (input/body) or `16 KiB` (head).
- **`SIGPIPE` protection:** Linux and modern macOS/BSD suppress `SIGPIPE` via `MSG_NOSIGNAL` or `SO_NOSIGPIPE`. On POSIX platforms lacking both, install `signal(SIGPIPE, SIG_IGN)` at process startup.

---

## Timeouts & Deadlines

All deadlines are configured in `capi_server_options` and checked at ~50 ms granularity. Timed-out connections close silently without sending an HTTP response and report `CAPI_OUTCOME_TIMEOUT` to `capi_on_finish` (if a request was active).

| Option | Default | Applies When | Behavior on Expiry |
| --- | --- | --- | --- |
| `idle_timeout_ms` | `15000` ms | Connection is idle between requests, or stalled mid-read / mid-write | Closes socket; emits `TIMEOUT` only if a request is active (no report for empty idle keep-alive sockets) |
| `request_timeout_ms` | `30000` ms | Total wall-clock time to receive a complete request (guards against slow-loris trickling even while bytes arrive) | Closes socket and emits `CAPI_OUTCOME_TIMEOUT` |
| `async_timeout_ms` | `30000` ms | Request handed off via `capi_work_submit` or `capi_async_begin` (replaces `idle_timeout_ms` while pending) | Closes socket, marks async token cancelled, emits `TIMEOUT`, and keeps buffers pinned until producer completes |
| `shutdown_timeout_ms` | `5000` ms | After `capi_server_stop` is called | Drains already-queued responses up to deadline, then closes remaining sockets; `capi_server_run` still waits for cancelled async producers to finish |

> **Async client disconnects:** While a request is awaiting background work, capi unwatches its socket fd to apply backpressure. An early client disconnect is therefore not necessarily detected until the async job completes (and write fails) or `async_timeout_ms` expires.

---

## Security Model & Hardening

Because capi is intentionally minimal, application security policies are explicit rather than magic:

1. **Bind loopback by default.** `capi_server_options.host` defaults to `"127.0.0.1"`. Only bind `"0.0.0.0"` or `"::"` when intentionally exposing the port.
2. **Terminate TLS at a reverse proxy.** capi has no built-in TLS or HTTP/2.
3. **Validate path parameters before touching files or storage.** Because capi never decodes `%2F` or normalizes `..`, validate any capture against a strict allowlist before constructing filenames or keys.
4. **Enforce Origin checks on browser-facing write endpoints.** If your service accepts HTML form POSTs (as in `examples/notes`, `examples/todo`, and `capi new --sqlite`), verify the `Origin` header on state-changing methods:

```c
static void origin_guard(capi_ctx *ctx) {
    const char *allowed_origin = capi_data(ctx); /* e.g., "https://app.example.com" */
    capi_str method = capi_request_method(ctx);
    if (!capi_str_eq(method, "GET") &&
        !capi_str_eq(method, "HEAD") &&
        !capi_str_eq(method, "OPTIONS")) {
        capi_str origin = capi_header(ctx, "Origin");
        if (origin.len > 0 && !capi_str_eq(origin, allowed_origin)) {
            capi_json(ctx, 403, "{\"error\":\"origin mismatch\"}");
            return;
        }
    }
    capi_set_header(ctx, "X-Content-Type-Options", "nosniff");
    capi_set_header(ctx, "Referrer-Policy", "same-origin");
    capi_next(ctx);
}
```

5. **Set tight limits for untrusted traffic.** Lower `max_header_bytes`, `max_body_bytes`, `max_response_bytes`, `max_arena_bytes`, and `max_connections` to match your real workload and RAM budget.
6. **Never trust `X-Forwarded-*` unless configured behind a trusted proxy** that strips and overwrites those headers from external clients.

---

## Deployment & Reverse Proxy Configuration

### Deploying Behind nginx

Ensure your proxy aligns body limits, passes `Host`, uses HTTP/1.1 keep-alive to the upstream, and buffers chunked client requests into a `Content-Length` body before forwarding to capi (since capi rejects `Transfer-Encoding: chunked` with `501`):

```nginx
upstream capi_backend {
    server 127.0.0.1:8080;
    server 127.0.0.1:8081;
    keepalive 32;
}

server {
    listen 443 ssl http2;
    server_name api.example.com;

    # Match capi's configured max_body_bytes:
    client_max_body_size 1m;

    location / {
        proxy_pass http://capi_backend;
        proxy_http_version 1.1;
        proxy_set_header Connection "";
        proxy_set_header Host $host;
        # Buffer request body so nginx forwards Content-Length instead of chunked:
        proxy_request_buffering on;
        proxy_read_timeout 30s;
        proxy_send_timeout 15s;
    }
}
```

### Scaling Across CPU Cores

Two clean patterns:

1. **Multi-process (recommended):** Run $N$ independent processes on loopback ports (e.g., `8080..8083`) behind a reverse proxy or load balancer. Zero shared mutable state, fault isolation per process.
2. **Multi-thread with shared immutable `capi_app`:** Build and configure one `capi_app`, then spawn $N$ threads each running its own `capi_server_listen` (on distinct ports) and `capi_server_run`. Because `capi_app` is frozen while servers are attached and each server owns its own `capi_server_error`, the framework itself requires no locking on the hot path; synchronize any shared application state in your handler data and `capi_on_error`/`capi_on_finish` callbacks.

### OS File Descriptor Limits

Every active connection consumes one file descriptor, plus the listener, reactor fd (`epoll`/`kqueue`), and two wake-pipe descriptors. Raise your process soft/hard `RLIMIT_NOFILE` above `max_connections + 64` (plus any database/file handles):

```sh
ulimit -n 8192
```

### Graceful Shutdown

Install `SIGINT` and `SIGTERM` handlers using `sigaction` and an `_Atomic(capi_server *)` pointer (never a non-atomic global):

```c
static _Atomic(capi_server *) active_server;

static void on_signal(int sig) {
    (void)sig;
    capi_server_stop(atomic_load_explicit(&active_server, memory_order_acquire));
}
```

Reset signals to `SIG_DFL` and store `NULL` before calling `capi_server_free(server)`. Let `capi_server_run` return naturally before freeing worker pools, database connections, templates, or `capi_app`. Long-running synchronous handlers cannot be preempted — keep handlers short or move blocking work to `capi::workers`.
