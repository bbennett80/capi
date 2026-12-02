# Background Workers & Asynchronous Requests

Because `capi` runs one event-loop thread per server, blocking disk I/O, slow SQLite queries, external subprocesses, or heavy CPU work should not run synchronously in handlers.

capi provides two layers:
1. **`capi::workers` (`<capi_workers.h>`):** A bounded POSIX thread pool with pre-allocated job slots, per-worker `init`/`dispose` hooks, cooperative cancellation, and stats snapshots. **Recommended for almost all applications.**
2. **`<capi_async.h>` (built into core):** Low-level async handoff primitives (`capi_async_available`, `capi_async_begin`, `capi_async_cancelled`, `capi_async_complete`) for bridging custom executors or external event loops.

---

## Build & Link (`capi::workers`)

- **Header:** [`include/capi_workers.h`](../include/capi_workers.h)
- **CMake option:** `-DCAPI_WITH_WORKERS=ON` (default `OFF`, links `Threads::Threads`)
- **CMake target:** `capi::workers` (links `capi::capi` publicly)
- **pkg-config:** `capi-workers` (includes `-pthread`)

```sh
make workers
./build-workers/capi_background
# With SQLite async example too:
make workers CMAKE_ARGS=-DCAPI_WITH_SQLITE=ON
./build-workers/capi_async_sqlite
```

In an installed consumer project:

```cmake
find_package(capi 0.5 CONFIG REQUIRED COMPONENTS workers)
target_link_libraries(my_app PRIVATE capi::workers)
```

---

## Worker Pool API Reference (`<capi_workers.h>`)

```c
typedef struct capi_workers capi_workers;
typedef struct capi_job capi_job;

typedef int  (*capi_worker_init_fn)(void *data, void **worker_state);
typedef void (*capi_worker_dispose_fn)(void *worker_state);

typedef struct {
    size_t threads;                /* 0: 4   (max: 256) */
    size_t capacity;               /* 0: 128 (max: 65536; ALL outstanding jobs) */
    capi_worker_init_fn init;      /* optional; runs once on each worker (0 = ok) */
    capi_worker_dispose_fn dispose;/* optional; runs on same worker for non-NULL state */
    void *data;                    /* borrowed by init; must outlive the pool */
} capi_workers_options;

CAPI_NODISCARD capi_workers *capi_workers_new(capi_workers_options options);
void capi_workers_free(capi_workers *pool);

typedef void (*capi_work_fn)(capi_job *job, void *worker_state, void *data);
typedef void (*capi_work_done_fn)(capi_ctx *ctx, void *data);

typedef enum {
    CAPI_WORK_ERROR       = -1, /* invalid args (EINVAL) or OOM (ENOMEM) */
    CAPI_WORK_OK          =  0, /* accepted; data owned by worker until done */
    CAPI_WORK_FULL        =  1, /* capacity reached; no callbacks run */
    CAPI_WORK_UNAVAILABLE =  2  /* dispatch, completion, ctx->failed, stopping, or async cap */
} capi_work_result;

CAPI_NODISCARD capi_work_result capi_work_submit(capi_ctx *ctx, capi_workers *pool,
                                                 capi_work_fn work,
                                                 capi_work_done_fn done,
                                                 void *data);
bool capi_job_cancelled(const capi_job *job);

typedef struct {
    size_t threads;     /* configured worker thread count */
    size_t capacity;    /* maximum total outstanding jobs */
    size_t queued;      /* waiting for a worker thread */
    size_t running;     /* currently executing work() */
    size_t outstanding; /* queued + running + completions awaiting event loop */
} capi_workers_stats;

void capi_workers_get_stats(capi_workers *pool, capi_workers_stats *stats);
```

### Detailed Return Codes & `errno` Semantics
- **`capi_workers_new`:** Waits for every worker's `init` to finish. If any `init` returns nonzero (or thread creation fails), joins all started threads, calls `dispose(state)` on every non-NULL state (including state set by the failing `init`), and returns `NULL` with `errno` set (`EINVAL` for bounds, `ENOMEM` for allocation, pthread error code, or `EIO` for failed `init`).
- **`capi_work_submit`:**
  - `CAPI_WORK_OK (0)`: Accepted into a pre-allocated slot (zero allocation in `workers.c`).
  - `CAPI_WORK_FULL (1)`: All `capacity` slots are in use (`outstanding == capacity`). `errno` is unchanged. Return `503` + `Retry-After`.
  - `CAPI_WORK_UNAVAILABLE (2)`: Request cannot go async — e.g., inside `capi_dispatch`, inside a completion callback, already submitted once, `ctx` is already failed, server is stopping, server reached `max_connections` in-flight async requests, or pool is stopping. `errno` is unchanged.
  - `CAPI_WORK_ERROR (-1)`: Invalid arguments (`!ctx || !pool || !work || !done`, `errno = EINVAL`; note `done` must be non-NULL while `data` may be `NULL`) or OOM allocating the async token (`errno = ENOMEM`, also records `CAPI_ERROR_OUT_OF_MEMORY` on `ctx`).
- **`capi_job_cancelled(job)`:** Returns `true` if `job == NULL` or the request was cancelled. Safe to call repeatedly inside `work()`.
- **`capi_workers_get_stats(pool, &stats)`:** Thread-safe, NULL-safe snapshot. During `done(ctx, data)`, `stats.outstanding` still includes the completing job until `done` returns.

---

## Example 1: Cooperative Cancellation & Pool Saturation Stats

```c
#include <capi_workers.h>
#include <stdio.h>

typedef struct {
    capi_str input;
    size_t newlines;
} count_job;

static void count_work(capi_job *job, void *worker_state, void *data) {
    (void)worker_state;
    count_job *j = data;
    for (size_t i = 0; i < j->input.len; ++i) {
        if ((i & 4095) == 0 && capi_job_cancelled(job)) return;
        if (j->input.data[i] == '\n') ++j->newlines;
    }
}

static void count_done(capi_ctx *ctx, void *data) {
    count_job *j = data;
    capi_json(ctx, 200, "");
    capi_printf(ctx, "{\"newlines\":%zu}", j->newlines);
}

static void count_endpoint(capi_ctx *ctx) {
    capi_workers *pool = capi_data(ctx);
    count_job *j = capi_alloc(ctx, sizeof(*j));
    if (!j) return;
    j->input = capi_body(ctx); /* remains pinned until work + done + defer finish */

    capi_work_result rc = capi_work_submit(ctx, pool, count_work, count_done, j);
    if (rc != CAPI_WORK_OK) {
        capi_set_header(ctx, "Retry-After", "1");
        capi_json(ctx, 503, "{\"error\":\"worker pool busy or unavailable\"}");
    }
}

static void pool_stats_endpoint(capi_ctx *ctx) {
    capi_workers *pool = capi_data(ctx);
    capi_workers_stats st = {0};
    capi_workers_get_stats(pool, &st);
    capi_json(ctx, 200, "");
    capi_printf(ctx,
        "{\"threads\":%zu,\"capacity\":%zu,\"queued\":%zu,\"running\":%zu,\"outstanding\":%zu}",
        st.threads, st.capacity, st.queued, st.running, st.outstanding);
}
```

---

## Example 2: Heap-Owned Worker Results Safely Freed With `capi_defer`

Because `done` is **skipped** when a request is cancelled (timeout or shutdown), never rely solely on `done` to free heap memory allocated by `work`. Register a `capi_defer` cleanup **before** submitting: `capi_defer` always runs on the event loop after `work` returns (even on cancellation).

```c
#include <capi_workers.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    capi_str input;
    char *output; /* heap-allocated by worker */
    size_t output_len;
    int err;
} transform_job;

static void cleanup_transform(void *data) {
    transform_job *j = data;
    free(j->output); /* runs on event loop AFTER work/done, even if cancelled */
}

static void transform_work(capi_job *job, void *worker_state, void *data) {
    (void)worker_state;
    transform_job *j = data;
    if (capi_job_cancelled(job)) return;

    j->output = malloc(j->input.len);
    if (!j->output) { j->err = 1; return; }
    for (size_t i = 0; i < j->input.len; ++i) {
        unsigned char c = (unsigned char)j->input.data[i];
        j->output[i] = (c >= 'a' && c <= 'z') ? (char)(c - 32) : (char)c;
    }
    j->output_len = j->input.len;
}

static void transform_done(capi_ctx *ctx, void *data) {
    transform_job *j = data;
    if (j->err) {
        capi_fail_with(ctx, CAPI_ERROR_OUT_OF_MEMORY, "transform_work");
        return;
    }
    capi_set_header(ctx, "Content-Type", "application/octet-stream");
    capi_write(ctx, j->output, j->output_len);
}

static void transform_endpoint(capi_ctx *ctx) {
    capi_workers *pool = capi_data(ctx);
    transform_job *j = capi_alloc(ctx, sizeof(*j));
    if (!j) return;
    if (capi_defer(ctx, cleanup_transform, j) != 0) return;

    j->input = capi_body(ctx);
    if (capi_work_submit(ctx, pool, transform_work, transform_done, j) != CAPI_WORK_OK) {
        capi_set_header(ctx, "Retry-After", "1");
        capi_text(ctx, 503, "Busy\n");
    }
}
```

---

## Ownership and Execution Order

1. **Before `capi_work_submit` returns OK:** Initialize every input field of `data`. The worker may begin executing *before* `capi_work_submit` returns — do not read or mutate `data` from the submitting handler after a successful submit.
2. **During `work(job, worker_state, data)`:**
   - **Never** call any `capi_ctx` API (or request-scoped `capi_sqlite_prepare` / `copy_*` / `begin`).
   - Request views (`capi_body`, `capi_path`, `capi_param`, `capi_header`) and `capi_alloc` arena memory remain valid even if the client disconnects or times out.
   - Do not retain `capi_job *` past the return of `work`.
3. **Middleware unwind order:** Post-`capi_next` middleware code runs synchronously when the endpoint returns — *before* `done` runs. Use `capi_on_finish` for final logging.
4. **During `done(ctx, data)` (on the event-loop thread):**
   - `capi_data(ctx)` is restored to the submitting handler's registration data; `capi_state(ctx)` is preserved.
   - Write headers/body, render templates, or redirect as usual. You cannot submit another async job from inside `done`.
   - Pipelined requests on the same connection wait for this response to finish before starting.
5. **Cancellation & `async_timeout_ms`:**
   - `async_timeout_ms` (default 30 s) replaces `idle_timeout_ms` while work is pending.
   - On timeout or `capi_server_stop`: socket closes, token is marked cancelled, `capi_on_finish` fires immediately (`TIMEOUT`/`SHUTDOWN`), queued cancelled jobs skip `work`, `done` is skipped, and `capi_defer` + arena teardown run after the producer finishes.
6. **Shutdown order:**
   - Call `capi_server_stop(server)`, wait for `capi_server_run(server)` to return (which waits for every in-flight async producer even past `shutdown_timeout_ms`), then call `capi_server_free(server)`, `capi_workers_free(pool)`, and `capi_app_free(app)` in that order.
   - `capi_workers_free` stops new submissions, **drains already-queued jobs**, joins all worker threads (running each worker's `dispose`), and releases the owner's reference. If completions are still queued on an event loop, internal reference counting defers destroying the pool struct until the final completion runs. Never call `capi_workers_free` from a worker callback or concurrently with another `capi_workers_free`.

---

## Per-Worker Resources and SQLite

Use `init` and `dispose` in `capi_workers_options` to own one SQLite connection (or other per-thread handle) per worker:

```c
#include <capi_sqlite.h>
#include <capi_workers.h>

static int worker_open_db(void *data, void **worker_state) {
    const char *db_path = data;
    sqlite3 *db = NULL;
    int rc = capi_sqlite_open(db_path, &db);
    *worker_state = db; /* dispose still runs on non-NULL state even if we return -1! */
    return rc == SQLITE_OK ? 0 : -1;
}

static void worker_close_db(void *worker_state) {
    sqlite3_close(worker_state);
}

/* At startup (after running schema/WAL setup on a startup connection): */
capi_workers *pool = capi_workers_new((capi_workers_options){
    .threads = 4,
    .capacity = 128,
    .init = worker_open_db,
    .dispose = worker_close_db,
    .data = (void *)db_path, /* must outlive the pool */
});
```

Inside `work(job, worker_state, data)`:
- Cast `sqlite3 *db = worker_state;`.
- Use native `sqlite3_prepare_v2`, `sqlite3_step`, `sqlite3_finalize`, and the context-free `capi_sqlite_bind_text` / `capi_sqlite_bind_blob`.
- Copy any text/blob columns you need into job-owned memory before finalizing the statement.
- See [`examples/async_sqlite.c`](../examples/async_sqlite.c) for a complete runnable server.

---

## Low-Level Asynchronous Handoff (`<capi_async.h>`)

For custom thread pools, `io_uring`/external event loops, or specialized executors, include `<capi_async.h>` explicitly (it is part of the core library `capi::capi` and does not require `capi::workers`):

```c
#include <capi_async.h>

typedef struct capi_async capi_async;
typedef void (*capi_async_done_fn)(capi_ctx *ctx, void *data);

bool capi_async_available(const capi_ctx *ctx);
CAPI_NODISCARD capi_async *capi_async_begin(capi_ctx *ctx);
bool capi_async_cancelled(const capi_async *pending);
void capi_async_complete(capi_async *pending, capi_async_done_fn done, void *data);
```

### Contract Rules
1. Call `capi_async_available(ctx)` and `capi_async_begin(ctx)` **only on the event-loop thread**, at most once per request, during a live server pipeline.
   - `capi_async_begin` returns `NULL` with `errno = EAGAIN` if unavailable (including `in_flight == max_connections` or `ctx->failed`), or `errno = ENOMEM` on allocation failure (which records `CAPI_ERROR_OUT_OF_MEMORY`).
2. Once `capi_async_begin` returns a non-NULL token, you **must** call `capi_async_complete(pending, done, data)` **exactly once** — even if scheduling fails afterward or `capi_async_cancelled(pending)` is true. Otherwise `capi_server_run` will wait forever at shutdown.
3. Calling `capi_async_complete` consumes `pending` and hands ownership back to the event loop; never access `pending`, request views, arena memory, or `data` afterward from the producer thread.
4. `done` may be `NULL`. When non-NULL, `done(ctx, data)` executes on the event-loop thread:
   - **`ctx != NULL`**: Request is still live; write the HTTP response and free any producer-owned resources.
   - **`ctx == NULL`**: Request was cancelled (timeout/shutdown); do **not** call any `capi_ctx` API — only free producer-owned resources.

### Example: Custom Executor Adapter Using `<capi_async.h>`

```c
#include <capi_async.h>
#include <pthread.h>
#include <stdlib.h>
#include <unistd.h>

typedef struct {
    capi_async *token;
    int result;
} custom_task;

static void custom_done(capi_ctx *ctx, void *data) {
    custom_task *task = data;
    if (ctx != NULL) {
        capi_json(ctx, 200, "");
        capi_printf(ctx, "{\"result\":%d}", task->result);
    }
    /* Always free heap-owned task struct, whether live or cancelled (ctx == NULL). */
    free(task);
}

static void *producer_thread(void *arg) {
    custom_task *task = arg;
    if (!capi_async_cancelled(task->token)) {
        /* Simulated external work: */
        task->result = 42;
    }
    capi_async_complete(task->token, custom_done, task);
    return NULL;
}

static void custom_async_handler(capi_ctx *ctx) {
    if (!capi_async_available(ctx)) {
        capi_text(ctx, 503, "Async unavailable\n");
        return;
    }

    custom_task *task = calloc(1, sizeof(*task));
    if (!task) {
        capi_fail_with(ctx, CAPI_ERROR_OUT_OF_MEMORY, "custom_task");
        return;
    }

    task->token = capi_async_begin(ctx);
    if (!task->token) {
        free(task);
        capi_text(ctx, 503, "Async capacity reached\n");
        return;
    }

    pthread_t tid;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    int rc = pthread_create(&tid, &attr, producer_thread, task);
    pthread_attr_destroy(&attr);
    if (rc != 0) {
        /* Scheduling failed AFTER begin: MUST still complete the token! */
        task->result = -1;
        capi_async_complete(task->token, custom_done, task);
    }
}
```

> Note: Production services should use a bounded executor like `capi::workers` rather than spawning unbounded detached threads per request.
