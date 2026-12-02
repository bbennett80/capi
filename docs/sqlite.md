# SQLite Integration

`capi::sqlite` is an optional, thin adapter around the native SQLite3 C API. It integrates SQLite statements, bindings, column copies, and transactions with capi's request arena and `capi_defer` cleanup — without an ORM, SQL string interpolation, global connection singleton, or hidden thread pool.

- **Header:** [`include/capi_sqlite.h`](../include/capi_sqlite.h)
- **CMake option:** `-DCAPI_WITH_SQLITE=ON` (default `OFF`, requires SQLite3 ≥ 3.8.7)
- **CMake target:** `capi::sqlite` (links `capi::capi` and `SQLite3::SQLite3` publicly)
- **pkg-config:** `capi-sqlite`

---

## Build & Link

```sh
# Build and test capi with SQLite enabled:
cmake -S . -B build-extras -DCMAKE_BUILD_TYPE=Release -DCAPI_WITH_SQLITE=ON
cmake --build build-extras -j
ctest --test-dir build-extras --output-on-failure
```

In an installed consumer project:

```cmake
find_package(capi 0.5 CONFIG REQUIRED COMPONENTS sqlite)
target_link_libraries(my_app PRIVATE capi::sqlite)
```

---

## Complete API Reference

Every function in `<capi_sqlite.h>` is marked `CAPI_NODISCARD` and returns standard SQLite result codes (`SQLITE_OK`, `SQLITE_MISUSE`, `SQLITE_NOMEM`, `SQLITE_TOOBIG`, `SQLITE_BUSY`, etc.):

```c
CAPI_NODISCARD int capi_sqlite_open(const char *path, sqlite3 **db);

CAPI_NODISCARD int capi_sqlite_prepare(capi_ctx *ctx, sqlite3 *db,
                                       const char *sql, sqlite3_stmt **stmt);
CAPI_NODISCARD int capi_sqlite_use(capi_ctx *ctx, sqlite3_stmt *stmt);

CAPI_NODISCARD int capi_sqlite_bind_text(sqlite3_stmt *stmt, int index, capi_str value);
CAPI_NODISCARD int capi_sqlite_bind_blob(sqlite3_stmt *stmt, int index, capi_str value);

CAPI_NODISCARD int capi_sqlite_copy_text(capi_ctx *ctx, sqlite3_stmt *stmt,
                                         int column, capi_str *value);
CAPI_NODISCARD int capi_sqlite_copy_blob(capi_ctx *ctx, sqlite3_stmt *stmt,
                                         int column, capi_str *value);

typedef struct capi_sqlite_tx capi_sqlite_tx;
typedef enum { CAPI_SQLITE_DEFERRED, CAPI_SQLITE_IMMEDIATE } capi_sqlite_tx_mode;

CAPI_NODISCARD int capi_sqlite_begin(capi_ctx *ctx, sqlite3 *db,
                                     capi_sqlite_tx_mode mode, capi_sqlite_tx **tx);
CAPI_NODISCARD int capi_sqlite_commit(capi_sqlite_tx *tx);
CAPI_NODISCARD int capi_sqlite_rollback(capi_sqlite_tx *tx);
```

---

## Connections & Startup Configuration

`capi_sqlite_open(path, &db)` opens a connection with:
- Flags: `SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_NOMUTEX`
- `sqlite3_extended_result_codes(*db, 1)`
- `sqlite3_busy_timeout(*db, 0)` (no hidden sleeping inside the event loop)
- `PRAGMA foreign_keys=ON`

It does **not** implicitly change `journal_mode` or `synchronous` — choose WAL and durability policies explicitly at startup.

> **Always close `*db` on failure too:** Matching `sqlite3_open_v2`, `*db` may be non-NULL even if `capi_sqlite_open` returns an error (either from open or from post-open pragma setup). Always call `sqlite3_close(db)` if `db != NULL`.

### Example: Opening SQLite, Enabling WAL, and Bootstrapping Schema

```c
#include <capi_sqlite.h>
#include <stdio.h>

static int open_database(const char *path, sqlite3 **out_db) {
    sqlite3 *db = NULL;
    int rc = capi_sqlite_open(path, &db);
    if (rc != SQLITE_OK) {
        fprintf(stderr, "sqlite open: %s\n", db ? sqlite3_errmsg(db) : "failed");
        sqlite3_close(db);
        return -1;
    }

    char *errmsg = NULL;
    rc = sqlite3_exec(db,
        "PRAGMA journal_mode=WAL;"
        "CREATE TABLE IF NOT EXISTS files ("
        "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
        "  name TEXT NOT NULL,"
        "  data BLOB NOT NULL"
        ");",
        NULL, NULL, &errmsg);
    if (rc != SQLITE_OK) {
        fprintf(stderr, "sqlite schema: %s\n", errmsg ? errmsg : sqlite3_errmsg(db));
        sqlite3_free(errmsg);
        sqlite3_close(db);
        return -1;
    }

    *out_db = db;
    return 0;
}
```

Open **one connection per event-loop thread** (never share a `NOMUTEX` connection concurrently across threads). Pass `db` or an application struct as handler `void *data`, and close `db` after `capi_server_run` returns and `capi_server_free` completes.

---

## Request-Scoped Statements vs. Long-Lived Cached Statements

capi supports both per-request statement preparation and startup-prepared statement reuse:

### 1. Per-Request Statements (`capi_sqlite_prepare`)
- Accepts **exactly one nonempty SQL statement**; trailing ASCII whitespace (` `, `\t`, `\n`, `\r`, `\f`, `\v`) is allowed, while empty SQL, multiple statements, and trailing comments are rejected with `SQLITE_MISUSE`.
- Registers automatic `sqlite3_finalize(stmt)` via `capi_defer`. **Never call `sqlite3_finalize` yourself** on a statement prepared with `capi_sqlite_prepare`. You may call `sqlite3_reset(stmt)` early to release locks or re-execute within the same request.
- If `capi_defer` fails due to `max_arena_bytes` or OOM, the statement is finalized immediately, `*stmt` is set to `NULL`, `CAPI_ERROR_MEMORY_LIMIT` / `CAPI_ERROR_OUT_OF_MEMORY` is recorded on `ctx`, and `SQLITE_NOMEM` is returned.

### 2. Long-Lived Cached Statements (`capi_sqlite_use`)
For high-throughput endpoints that prepare a `sqlite3_stmt *` once at startup (via native `sqlite3_prepare_v2`), register it at the start of the handler with `capi_sqlite_use(ctx, stmt)`:
- Registers `sqlite3_reset(stmt)` + `sqlite3_clear_bindings(stmt)` via `capi_defer`, **without finalizing** the statement.
- Guarantees locks/cursors and transient bound values are released even on early returns or handler errors.
- Finalize the long-lived statement yourself during application shutdown before `sqlite3_close(db)`.

### Example: Comparing `capi_sqlite_prepare` and `capi_sqlite_use`

```c
typedef struct {
    sqlite3 *db;
    sqlite3_stmt *find_by_id; /* prepared once at startup via sqlite3_prepare_v2 */
} store_ctx;

/* Hot read path using a startup-prepared statement: */
static void get_file_name(capi_ctx *ctx) {
    store_ctx *st = capi_data(ctx);
    int64_t id = 0;
    if (capi_param_i64(ctx, "id", 1, INT64_MAX, &id) != CAPI_INPUT_FOUND) {
        capi_text(ctx, 400, "Invalid ID\n");
        return;
    }

    if (capi_sqlite_use(ctx, st->find_by_id) != SQLITE_OK) return; /* arena failed */
    if (sqlite3_bind_int64(st->find_by_id, 1, id) != SQLITE_OK) {
        capi_fail_with(ctx, CAPI_ERROR_DATABASE, "bind_id");
        return;
    }

    int rc = sqlite3_step(st->find_by_id);
    if (rc == SQLITE_DONE) {
        capi_text(ctx, 404, "Not found\n");
        return;
    }
    if (rc != SQLITE_ROW) {
        capi_fail_with(ctx, CAPI_ERROR_DATABASE, "step_file");
        return;
    }

    capi_str name;
    if (capi_sqlite_copy_text(ctx, st->find_by_id, 0, &name) != SQLITE_OK) return;
    capi_json(ctx, 200, "{\"name\":");
    capi_json_string(ctx, name);
    capi_write(ctx, "}", 1);
    /* capi_defer automatically runs sqlite3_reset + sqlite3_clear_bindings here. */
}
```

---

## Binding & Copying Text and Blobs

### Binding (`capi_sqlite_bind_text`, `capi_sqlite_bind_blob`)
- **Context-free:** Neither function takes `capi_ctx *`, so both are safe to use on background worker threads too.
- **1-based bind index**, matching native SQLite.
- Copies bytes with `SQLITE_TRANSIENT` and preserves embedded NUL bytes.
- `{NULL, 0}` binds an **empty** TEXT/BLOB (`""`), **not** SQL `NULL` (use native `sqlite3_bind_null(stmt, index)` for `NULL`).
- `{NULL, >0}` is rejected with `SQLITE_MISUSE`; `value.len > INT_MAX` returns `SQLITE_TOOBIG`.

### Copying Columns (`capi_sqlite_copy_text`, `capi_sqlite_copy_blob`)
SQLite's native `sqlite3_column_text` / `sqlite3_column_blob` pointers are invalidated on the next `sqlite3_step` or `sqlite3_reset`. Use the copy helpers whenever you retain values across rows (e.g., building a template list):
- **0-based column index**; requires an active row (`sqlite3_data_count(stmt) > 0`), else returns `SQLITE_MISUSE`.
- Copies bytes into the request arena (`capi_alloc(ctx, size + 1)`), so every non-NULL copy is **NUL-terminated** and lives through the entire request and deferred cleanup.
- **SQL `NULL` vs. empty value distinction:**
  - SQL `NULL` → returns `SQLITE_OK` with `*value = {NULL, 0}`.
  - Empty non-NULL text or 0-byte blob → returns `SQLITE_OK` with `{non-NULL pointer, 0}`.
- If arena allocation hits `max_arena_bytes`, returns `SQLITE_NOMEM` while recording `CAPI_ERROR_MEMORY_LIMIT` on `ctx` (tainting the response for 500 substitution).

### Example: Storing and Retrieving Binary Blobs

```c
static void upload_blob(capi_ctx *ctx) {
    sqlite3 *db = capi_data(ctx);
    capi_str name = capi_param(ctx, "name");
    capi_str body = capi_body(ctx);

    sqlite3_stmt *stmt = NULL;
    int rc = capi_sqlite_prepare(ctx, db,
        "INSERT INTO files(name, data) VALUES(?1, ?2)", &stmt);
    if (rc == SQLITE_OK) rc = capi_sqlite_bind_text(stmt, 1, name);
    if (rc == SQLITE_OK) rc = capi_sqlite_bind_blob(stmt, 2, body);
    if (rc == SQLITE_OK) rc = sqlite3_step(stmt);
    if (rc != SQLITE_DONE) {
        if ((rc & 0xff) == SQLITE_BUSY || (rc & 0xff) == SQLITE_LOCKED) {
            capi_set_header(ctx, "Retry-After", "1");
            capi_text(ctx, 503, "Database busy\n");
            return;
        }
        capi_fail_with(ctx, CAPI_ERROR_DATABASE, "upload_blob");
        return;
    }
    capi_json(ctx, 201, "");
    capi_printf(ctx, "{\"id\":%" PRId64 "}", (int64_t)sqlite3_last_insert_rowid(db));
}

static void download_blob(capi_ctx *ctx) {
    sqlite3 *db = capi_data(ctx);
    int64_t id = 0;
    if (capi_param_i64(ctx, "id", 1, INT64_MAX, &id) != CAPI_INPUT_FOUND) {
        capi_text(ctx, 400, "Invalid ID\n");
        return;
    }

    sqlite3_stmt *stmt = NULL;
    int rc = capi_sqlite_prepare(ctx, db, "SELECT data FROM files WHERE id = ?1", &stmt);
    if (rc == SQLITE_OK) rc = sqlite3_bind_int64(stmt, 1, id);
    if (rc == SQLITE_OK) rc = sqlite3_step(stmt);
    if (rc == SQLITE_DONE) { capi_text(ctx, 404, "Not found\n"); return; }
    if (rc != SQLITE_ROW) { capi_fail_with(ctx, CAPI_ERROR_DATABASE, "download_blob"); return; }

    capi_str payload;
    if (capi_sqlite_copy_blob(ctx, stmt, 0, &payload) != SQLITE_OK) return;
    capi_set_header(ctx, "Content-Type", "application/octet-stream");
    capi_write(ctx, payload.data, payload.len);
}
```

---

## Managed Transactions

- **`capi_sqlite_begin(ctx, db, mode, &tx)`**:
  - `mode` is `CAPI_SQLITE_DEFERRED` (`BEGIN DEFERRED`) or `CAPI_SQLITE_IMMEDIATE` (`BEGIN IMMEDIATE`, recommended for writes to detect lock contention immediately).
  - Transactions **do not nest**; calling `begin` while `sqlite3_get_autocommit(db) == 0` returns `SQLITE_MISUSE`. Do not mix raw `BEGIN`/`COMMIT`/`ROLLBACK` SQL with managed transactions.
  - Allocates `tx` in the request arena and registers a deferred rollback handler via `capi_defer`.
- **`capi_sqlite_commit(tx)`**:
  - Executes `COMMIT`. Only a successful commit (`SQLITE_OK`) disables automatic cleanup rollback. If `COMMIT` fails (e.g., deferred foreign-key violation), `tx` remains active so deferred cleanup still executes `ROLLBACK`.
- **`capi_sqlite_rollback(tx)`**:
  - Explicitly rolls back early (useful when you want to inspect or retry/handle a failure before returning). Calling commit or rollback on an already ended transaction returns `SQLITE_MISUSE`.
- **Cleanup ordering & rollback failure:**
  - Because `capi_defer` runs in **LIFO** order, statements prepared or registered via `capi_sqlite_use` *after* `capi_sqlite_begin` are finalized/reset *before* rollback runs. (Statements prepared *before* `capi_sqlite_begin` clean up *after* rollback — avoid leaving pre-begin cursors open across a transaction.)
  - If SQLite already implicitly rolled back to autocommit mode, deferred cleanup silently skips `ROLLBACK`.
  - If deferred `ROLLBACK` fails, capi calls `capi_fail_with(ctx, CAPI_ERROR_DATABASE, "capi_sqlite_rollback")`, tainting the response for a clean 500.

### Example: Multi-Statement Write Transaction With Contention Handling

```c
static void handle_db_busy(capi_ctx *ctx, int rc, const char *op) {
    int base = rc & 0xff;
    if (base == SQLITE_BUSY || base == SQLITE_LOCKED) {
        capi_set_header(ctx, "Retry-After", "1");
        capi_json(ctx, 503, "{\"error\":\"database busy\"}");
        return;
    }
    if (base == SQLITE_CONSTRAINT) {
        capi_json(ctx, 409, "{\"error\":\"constraint conflict\"}");
        return;
    }
    capi_fail_with(ctx, CAPI_ERROR_DATABASE, op);
}

static void transfer_balance(capi_ctx *ctx) {
    sqlite3 *db = capi_data(ctx);
    int64_t from_id = 0, to_id = 0, amount = 0;
    if (capi_form_i64(ctx, "from", 1, INT64_MAX, &from_id) != CAPI_INPUT_FOUND ||
        capi_form_i64(ctx, "to", 1, INT64_MAX, &to_id) != CAPI_INPUT_FOUND ||
        capi_form_i64(ctx, "amount", 1, 1000000, &amount) != CAPI_INPUT_FOUND ||
        from_id == to_id) {
        capi_json(ctx, 422, "{\"error\":\"invalid transfer parameters\"}");
        return;
    }

    capi_sqlite_tx *tx = NULL;
    int rc = capi_sqlite_begin(ctx, db, CAPI_SQLITE_IMMEDIATE, &tx);
    if (rc != SQLITE_OK) { handle_db_busy(ctx, rc, "tx_begin"); return; }

    sqlite3_stmt *debit = NULL, *credit = NULL;
    rc = capi_sqlite_prepare(ctx, db,
        "UPDATE accounts SET balance = balance - ?1 WHERE id = ?2 AND balance >= ?1",
        &debit);
    if (rc == SQLITE_OK) rc = sqlite3_bind_int64(debit, 1, amount);
    if (rc == SQLITE_OK) rc = sqlite3_bind_int64(debit, 2, from_id);
    if (rc == SQLITE_OK) rc = sqlite3_step(debit);
    if (rc != SQLITE_DONE) { handle_db_busy(ctx, rc, "debit"); return; } /* auto rollback */

    if (sqlite3_changes(db) == 0) {
        /* Explicit early rollback is optional; returning also rolls back. */
        (void)capi_sqlite_rollback(tx);
        capi_json(ctx, 409, "{\"error\":\"insufficient funds\"}");
        return;
    }

    rc = capi_sqlite_prepare(ctx, db,
        "UPDATE accounts SET balance = balance + ?1 WHERE id = ?2", &credit);
    if (rc == SQLITE_OK) rc = sqlite3_bind_int64(credit, 1, amount);
    if (rc == SQLITE_OK) rc = sqlite3_bind_int64(credit, 2, to_id);
    if (rc == SQLITE_OK) rc = sqlite3_step(credit);
    if (rc != SQLITE_DONE) { handle_db_busy(ctx, rc, "credit"); return; }

    if (sqlite3_changes(db) == 0) {
        capi_json(ctx, 404, "{\"error\":\"destination account not found\"}");
        return; /* auto rollback */
    }

    /* Build response before commit so writer errors roll back the transaction: */
    capi_json(ctx, 200, "{\"status\":\"transferred\"}");
    if (capi_request_error(ctx).code != CAPI_ERROR_NONE) return; /* auto rollback */

    rc = capi_sqlite_commit(tx);
    if (rc != SQLITE_OK) { handle_db_busy(ctx, rc, "tx_commit"); return; }
}
```

---

## Latency, Contention & Background Workers

SQLite runs synchronously on the calling thread. Even with `busy_timeout = 0`, disk writes, checkpoints, and large scans block the event loop thread.

- For fast local/read-heavy services, keep queries indexed, limit result sizes, and handle `(rc & 0xff) == SQLITE_BUSY || SQLITE_LOCKED` with `503` + `Retry-After: 1`.
- For heavier queries or disk contention, offload SQLite to `capi::workers` using **one SQLite connection per worker thread** created in `capi_workers_options.init` and closed in `dispose`.
  - On worker threads, use native `sqlite3_prepare_v2`/`sqlite3_step`/`sqlite3_finalize` and the context-free `capi_sqlite_bind_text`/`capi_sqlite_bind_blob` helpers. Never call `capi_sqlite_prepare`, `capi_sqlite_use`, `capi_sqlite_copy_*`, or `capi_sqlite_begin` on a worker thread.
  - See [Per-Worker SQLite in the Workers Guide](workers.md#per-worker-resources-and-sqlite) and [`examples/async_sqlite.c`](../examples/async_sqlite.c).
