# CLI & Resource Generators

For a complete step-by-step walkthrough from fresh install to a browser UI with HTML templates and CSS, see [Build a todo app for the web](../examples/todo/README.md).

The `capi` CLI scaffolds core-only or SQLite-backed C11 projects and generates editable SQLite CRUD controllers. The CLI binary itself is pure C11 with no SQLite dependency and embeds its source templates (`tools/templates/*`) at build time, so the installed executable works independently of the source checkout.

---

## Install the CLI

From the capi repository root (include `-DCAPI_WITH_SQLITE=ON` if you want to build generated `--sqlite` apps):

```sh
cmake -S . -B build-cli -DCMAKE_BUILD_TYPE=Release \
  -DCAPI_WITH_SQLITE=ON -DCMAKE_INSTALL_PREFIX="$HOME/.local"
cmake --build build-cli -j
cmake --install build-cli
```

Ensure `$HOME/.local/bin` is on your `PATH`, or invoke `"$HOME/.local/bin/capi"` directly.

---

## Commands & Flags

```text
capi new <directory> [--sqlite]
capi generate resource <plural_name> <field[:type]>... [--dry-run]
capi g resource <plural_name> <field[:type]>... [--dry-run]
capi routes
capi --help | -h | help
capi generate --help | -h | help
capi g --help | -h | help
capi --version | -v
```

- **Position-independent flags:** `--sqlite` may appear before or after `<directory>` (`capi new --sqlite my-api` works), and `--dry-run` may appear anywhere after `generate`/`g`. `<directory>` must not begin with `-`.
- **Core-only starter (`capi new my-service`):** Creates `main.c`, `CMakeLists.txt` (`capi::capi`), `.gitignore`, and `README.md` with a minimal `GET /` JSON endpoint on port 8080 and `SIGINT`/`SIGTERM` handling.
- **SQLite CRUD starter (`capi new my-api --sqlite`):** Sets up a manifest-driven project linking `capi::sqlite`, with WAL enabled, security/Origin middleware, and automatic CMake resource wiring.

---

## Quick Start: Generating a CRUD API

```sh
capi new my-api --sqlite
cd my-api
capi generate resource posts title:string body:text views:integer published:boolean
capi routes
cmake -S . -B build -DCMAKE_PREFIX_PATH="$HOME/.local"
cmake --build build -j
./build/app
```

Open http://127.0.0.1:8080/ for the hello endpoint, or open **http://127.0.0.1:8080/docs** for interactive **Swagger UI** backed by **http://127.0.0.1:8080/openapi.json**. Every generated CRUD resource automatically tags its routes and documents its path/query parameters, URL-encoded form fields, and response schemas. See the [OpenAPI & Swagger UI guide](openapi.md#cli-sqlite-crud-integration).

Launch options for `./build/app`:
- `./build/app [database_path] [port]` (defaults: `app.db`, port `8080`; port `0` selects an ephemeral port).
- Stop gracefully with `Ctrl+C`.

Exercise the generated API in another terminal:

```sh
# Create (201 Created + Location: /posts/1)
curl -i --data-urlencode 'title=First post' \
  --data-urlencode 'body=A note worth keeping.' \
  --data-urlencode 'views=0' \
  --data-urlencode 'published=false' \
  http://127.0.0.1:8080/posts

# List with pagination (200 OK)
curl 'http://127.0.0.1:8080/posts?limit=10&offset=0'

# Show single item (200 OK)
curl http://127.0.0.1:8080/posts/1

# Full replacement (PUT requires all fields)
curl -X PUT \
  --data-urlencode 'title=Updated post' \
  --data-urlencode 'body=Revised body.' \
  --data-urlencode 'views=5' \
  --data-urlencode 'published=true' \
  http://127.0.0.1:8080/posts/1

# Partial update (PATCH updates only supplied fields)
curl -X PATCH --data-urlencode 'views=6' http://127.0.0.1:8080/posts/1

# Delete (204 No Content)
curl -i -X DELETE http://127.0.0.1:8080/posts/1
```

---

## Identifiers, Field Types & Validation Rules

### Naming Limits
- Use the exact URL collection name (`posts`, `people`, `purchase_orders`); capi does not guess English plurals.
- Resource and field names must match `[a-z][a-z0-9_]*` and be **1–32 bytes**.
- Limits: **1–16 fields** per resource, **up to 64 resources** per project.
- `id` is reserved as an automatic positive `INTEGER PRIMARY KEY AUTOINCREMENT` and must not be declared.
- Resource names beginning with SQLite's reserved `sqlite_` prefix are rejected.
- SQL identifiers are double-quoted, so field names like `select` or `order` work safely.

### Field Types & Generated SQLite Constraints

| Type | Form Input Accepted | SQLite Column & `CHECK` Constraint |
| --- | --- | --- |
| `string` *(default when `:type` omitted)* | 1–255 UTF-8 bytes | `TEXT NOT NULL CHECK(typeof("col")='text' AND length(CAST("col" AS BLOB)) BETWEEN 1 AND 255)` |
| `text` | 0–4096 UTF-8 bytes | `TEXT NOT NULL CHECK(typeof("col")='text' AND length(CAST("col" AS BLOB)) BETWEEN 0 AND 4096)` |
| `integer` | Strict signed 64-bit decimal (`int64_t`) | `INTEGER NOT NULL CHECK(typeof("col")='integer')` |
| `boolean` | `true`, `false`, `1`, or `0` | `INTEGER NOT NULL CHECK(typeof("col")='integer' AND "col" IN (0,1))` |

- Text fields (`string` and `text`) are validated with `capi_utf8_valid` and reject embedded NULs, ASCII control bytes `< 32` other than `\t`, `\n`, `\r`, and DEL (`127`). No silent trimming occurs.
- Requests must send `Content-Type: application/x-www-form-urlencoded` (charset parameters like `; charset=UTF-8` are accepted).
- `POST` and `PUT` require every declared field. `PATCH` updates only supplied fields and requires at least one known field. Unknown fields are ignored and first duplicate field wins.
- JSON responses escape strings with `capi_json_string` and serialize booleans as native JSON `true`/`false`.

---

## Generated Routes, Headers & Status Codes

| Method | Path | Success Status | Behavior |
| --- | --- | --- | --- |
| `GET` | `/<name>` | `200` | JSON array ordered by `id DESC`; query `?limit=20` (`1..100`) and `?offset=0` (`0..INT64_MAX`) |
| `GET` | `/<name>/:id` | `200` | JSON object for positive integer `id` |
| `POST` | `/<name>` | `201` | Created JSON object + `Location: /<name>/<id>` header |
| `PUT` | `/<name>/:id` | `200` | Full replacement JSON object |
| `PATCH` | `/<name>/:id` | `200` | Partially updated JSON object |
| `DELETE` | `/<name>/:id` | `204` | Empty body |

Error statuses produced by generated controllers and starter middleware:
- `400`: Invalid `:id`, invalid `limit`/`offset`, or malformed percent encoding.
- `403`: Browser write (`POST`/`PUT`/`PATCH`/`DELETE`) with a mismatched `Origin` header (`{"error":"Origin does not match this server"}`). Clients omitting `Origin` (e.g., `curl`) are allowed.
- `404`: Row not found.
- `409`: SQLite constraint conflict (`SQLITE_CONSTRAINT`).
- `415`: Missing or unsupported `Content-Type` (expected `application/x-www-form-urlencoded`).
- `422`: Missing/invalid field (`{"error":"Invalid or missing field","field":"<name>"}`) or empty `PATCH`.
- `503`: SQLite busy/locked (`Retry-After: 1`, `{"error":"Database busy"}`).
- `500`: Internal database error (logged to `stderr`, recorded via `capi_fail_with(..., CAPI_ERROR_DATABASE, ...)`).

The starter middleware in `main.c` also sets `X-Content-Type-Options: nosniff` and `Cache-Control: no-store` on every response.

`capi routes` prints `GET /`, `GET /docs`, `GET /openapi.json`, and the 6 generated routes for every resource in `.capi/resources`. Hand-written routes in `main.c` are not introspected; `HEAD` and `OPTIONS` are handled automatically by capi.

---

## Exported Functions & Composing With Routers

Each generated `resources/<name>.h` exports **two** functions:

```c
#include <capi_sqlite.h>

CAPI_NODISCARD capi_router *resource_posts_router(sqlite3 *db);
CAPI_NODISCARD int resource_posts_register(capi_app *app, sqlite3 *db);
```

- **`resource_<name>_register(app, db)`:** Bootstraps the table (`CREATE TABLE IF NOT EXISTS`), checks expected columns via `PRAGMA table_info`, builds the router via `resource_<name>_router(db)`, mounts it at `/<name>`, and frees the router. Called automatically by `app_resources_register(app, db)`.
- **`resource_<name>_router(db)`:** Returns a reusable `capi_router` containing the six CRUD endpoints (`""` and `"/:id"`). Use this when you want to mount a generated resource under a custom prefix (such as `/api/v1/posts`) or attach scoped authentication middleware:

```c
#include "resources/posts.h"

static int mount_protected_posts(capi_app *app, sqlite3 *db, void *auth_cfg) {
    /* Bootstrap table first (or call your own migration), then build router: */
    capi_router *posts = resource_posts_router(db);
    if (!posts) return -1;

    int rc = capi_router_use(posts, require_auth, auth_cfg) ||
             capi_include_router(app, "/api/v1/posts", posts);
    capi_router_free(posts);
    return rc;
}
```

---

## Project Layout, Locking & Safety

```text
my-api/
  CMakeLists.txt        reads .capi/resources; generates build/resources.c
  README.md             project usage notes
  .gitignore            ignores build/, app.db*, .capi/lock, .capi/resources.tmp.*
  main.c                server startup, SQLite WAL, Origin/security middleware
  resources.h           declares app_resources_register(app, db)
  .capi/
    project             format marker ("capi-sqlite-project-v1")
    resources           one resource name per line (manifest)
  resources/
    posts.h             resource_posts_router & resource_posts_register
    posts.c             schema, validation, SQL, 6 handlers (yours to edit)
```

Safety guarantees:
- **Never overwrites existing code:** `capi generate` uses exclusive file creation (`O_EXCL`) and refuses existing files, directories, or symlinks at output paths. There is no destructive `--force` flag.
- **Symlink hardening:** Rejects symlinks for `.capi/`, `resources/`, `.capi/project`, `.capi/resources`, and `.capi/lock`.
- **Concurrency & atomicity:** Acquires a nonblocking whole-file write lock on `.capi/lock`, writes the updated manifest to a temp file, and publishes it via atomic `rename()`. Generation errors clean up only files created by that invocation. Use `--dry-run` to preview planned files and routes without touching disk.
- **Automatic build reconfiguration:** `CMakeLists.txt` tracks `.capi/resources` via `CMAKE_CONFIGURE_DEPENDS`, so running `cmake --build build` after generating a new resource automatically reconfigures and wires it in. The CLI never edits `main.c`, `CMakeLists.txt`, or previously generated controllers.

---

## Schema & Transaction Behavior

- Startup runs `CREATE TABLE IF NOT EXISTS` and verifies column names, declared types, `NOT NULL`, and `INTEGER PRIMARY KEY`. It is a table bootstrapper, **not** a schema migration tool — schema edits to existing tables require explicit SQL migrations.
- All writes (`POST`, `PUT`, `PATCH`, `DELETE`) use `CAPI_SQLITE_IMMEDIATE` transactions and explicit `capi_sqlite_commit`.
- For `POST`, `PUT`, and `PATCH`, the response JSON is constructed and the statement reset **before** commit so validation/arena/serialization errors trigger automatic rollback. If `capi_sqlite_commit` fails on `POST`, the controller calls `capi_remove_header(ctx, "Location")` before returning the database error response.
- SQLite runs synchronously on the event-loop thread. For blocking storage workloads, move queries to `capi::workers` (see [Workers & SQLite](workers.md#per-worker-resources-and-sqlite)).
