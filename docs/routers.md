# Reusable Routers

Routers let you organize routes and scoped middleware into self-contained C modules, nest route groups under prefixes (including parameterized prefixes), and mount the same group under multiple URLs or applications.

Routers belong to the dependency-free core (`<capi.h>`) and use the exact same segment trie, handlers, and request APIs as direct `capi_route` registrations. Inclusion copies a **snapshot** atomically at setup time, so builder handles can be freed immediately afterward and requests pay zero router-specific allocation overhead.

---

## API Reference

```c
CAPI_NODISCARD capi_router *capi_router_new(void);
void capi_router_free(capi_router *router);
const char *capi_router_error(const capi_router *router);

CAPI_NODISCARD int capi_router_route(capi_router *router, capi_method method,
                                     const char *path, capi_handler handler, void *data);
CAPI_NODISCARD int capi_router_use(capi_router *router, capi_handler middleware, void *data);
CAPI_NODISCARD int capi_router_include(capi_router *parent, const char *prefix,
                                       const capi_router *child);
CAPI_NODISCARD int capi_include_router(capi_app *app, const char *prefix,
                                       const capi_router *router);
```

All setup calls return `0` on success and `-1` on failure. Inspect `capi_router_error(router)` after builder failures (`"null router"` if `router == NULL`) or `capi_app_error(app)` after `capi_include_router` failures. All functions returning `int` or `capi_router *` are marked `CAPI_NODISCARD`.

---

## Defining and Mounting a Route Group

```c
#include <capi.h>
#include <inttypes.h>
#include <stdio.h>

static void list_users(capi_ctx *ctx) {
    capi_json(ctx, 200, "[{\"id\":1},{\"id\":2}]");
}

static void show_user(capi_ctx *ctx) {
    int64_t id = 0;
    if (capi_param_i64(ctx, "id", 1, INT64_MAX, &id) != CAPI_INPUT_FOUND) {
        capi_json(ctx, 400, "{\"error\":\"invalid user id\"}");
        return;
    }
    capi_json(ctx, 200, "");
    capi_printf(ctx, "{\"id\":%" PRId64 "}", id);
}

static int mount_users(capi_app *app) {
    capi_router *users = capi_router_new();
    if (!users) return -1;

    if (capi_router_route(users, CAPI_GET, "", list_users, NULL) ||
        capi_router_route(users, CAPI_GET, "/:id", show_user, NULL)) {
        fprintf(stderr, "users router: %s\n", capi_router_error(users));
        capi_router_free(users);
        return -1;
    }

    int rc = capi_include_router(app, "/users", users);
    if (rc != 0) {
        fprintf(stderr, "include users: %s\n", capi_app_error(app));
    }
    capi_router_free(users); /* snapshot copied; safe to free now */
    return rc;
}
```

This registers `GET /users` and `GET /users/:id`.

---

## Prefixes, Paths & Parameterized Mounts

| Local Route Path | Mount Prefix | Effective Path |
| --- | --- | --- |
| `""` | `/users` | `/users` |
| `/` | `/users` | `/users/` |
| `/:id` | `/users` | `/users/:id` |
| `/files/*rest` | `/api` | `/api/files/*rest` |
| `/:id` | `/orgs/:org/users` | `/orgs/:org/users/:id` |
| `""` | `""` or `/` | `/` |
| `/` | `""` or `/` | `/` |

### Path Joining Rules
- **`""` vs `"/"`**: An empty local path (`""`) matches the mount prefix itself; `"/"` explicitly appends a trailing slash beneath a non-root prefix. Because capi treats `/users` and `/users/` as distinct routes, a router may define both — **unless** it is included at root (`""` or `"/"`), where both would collide on `/` and cause `capi_include_router` to fail atomically without adding either route.
- **Valid prefixes**: Must be `""`, `"/"`, or an absolute path starting with `'/'` without a trailing slash (e.g., `"/api/v1"` or `"/orgs/:org"`). Catch-all wildcards (`*rest`) are not permitted in prefixes; only local routes may end with `*catch_all`.
- **Combined parameters & limits**: Parameter names must be unique across the entire joined path (mounting `/:id` under `/orgs/:id` fails). Standard limits (**4096 bytes**, **128 segments**, **16 captures**) apply to the joined path.
- **Full path preserved**: `capi_path(ctx)` always returns the full request path (e.g., `/orgs/acme/users/42`), and `capi_param(ctx, ...)` sees captures from both the mount prefix and the local route (`org` and `id`). Requests perform one trie lookup with no path stripping.

### Example: Parameterized Prefix Captures

```c
static void show_org_member(capi_ctx *ctx) {
    capi_str org = capi_param(ctx, "org");
    capi_str member = capi_param(ctx, "member");
    capi_json(ctx, 200, "{\"org\":");
    capi_json_string(ctx, org);
    capi_write(ctx, ",\"member\":", 10);
    capi_json_string(ctx, member);
    capi_write(ctx, "}", 1);
}

/* Router defines "/:member"; mounted under "/orgs/:org/members": */
/* Request: GET /orgs/acme/members/ada -> {"org":"acme","member":"ada"} */
```

---

## Scoped Middleware & Execution Order

`capi_router_use(router, middleware, data)` attaches middleware to **every endpoint in that router**, regardless of whether `capi_router_route` was called before or after `capi_router_use`.

```mermaid
flowchart LR
    A["App middleware (capi_use)"] --> B["Outer router middleware"]
    B --> C["Inner router middleware"]
    C --> D["Endpoint handler"]
    D --> E["Unwind (reverse order)"]
    E --> F["Async completion (if any)"]
    F --> G["capi_defer cleanup (LIFO)"]
    G --> H["capi_on_finish report"]
```

### Important Scoping Rules
1. **Only matched endpoints run router middleware.** An unrelated route that happens to share a URL prefix (registered directly with `capi_route` or via a different router) does **not** inherit the router's middleware.
2. **404, 405, and automatic OPTIONS bypass router middleware.** Because no endpoint was selected, only app-level `capi_use` middleware runs for those responses.
3. **HEAD fallback inherits GET's router middleware.** Explicitly registered `OPTIONS` or `CAPI_ANY` handlers on the router run the router's middleware.
4. **Scoped `capi_data(ctx)`:** Every app middleware, router middleware, and endpoint receives its own registration `void *data`, restored automatically as `capi_next(ctx)` unwinds.
5. **Async unwind:** Synchronous code after `capi_next(ctx)` still runs before async worker completion. Use `capi_on_finish` for final logging and metrics.

### Example: Scoped Authorization Middleware

```c
static void require_bearer(capi_ctx *ctx) {
    const char *expected = capi_data(ctx);
    if (!capi_str_eq(capi_header(ctx, "Authorization"), expected)) {
        capi_set_header(ctx, "WWW-Authenticate", "Bearer");
        capi_json(ctx, 401, "{\"error\":\"unauthorized\"}");
        return;
    }
    capi_next(ctx);
}

/* Attach to router before including into app or parent router: */
if (capi_router_use(users, require_bearer, "Bearer local-demo")) {
    fprintf(stderr, "middleware error: %s\n", capi_router_error(users));
}
```

---

## Nesting, Snapshots & Multi-Prefix Reuse

A `capi_router` can include child routers via `capi_router_include(parent, prefix, child)`, and the same router can be included under multiple prefixes or across multiple `capi_app` instances.

```c
/* Build child module (e.g., users.c) */
capi_router *users = users_router_new(auth_token);

/* Group into an API router with shared API-level middleware */
capi_router *api = capi_router_new();
int failed = !users || !api ||
             capi_router_use(api, api_version_header, NULL) ||
             capi_router_include(api, "/users", users) ||
             capi_include_router(app, "/api/v1", api) ||
             capi_include_router(app, "/api/latest", api);

capi_router_free(users);
capi_router_free(api);
if (failed) { /* inspect error and abort setup */ }
```

### Snapshot & Ownership Rules
- **Snapshots are taken at include time.** Modifying `child` after `capi_router_include(parent, ..., child)` does **not** affect `parent`. Modifying `router` after `capi_include_router(app, ..., router)` does **not** affect `app`.
- **No self-inclusion.** `capi_router_include(r, "/x", r)` fails cleanly.
- **Borrowed `void *data`:** Inclusion deep-copies joined paths, parameter names, and middleware arrays, but **borrows** every `void *data` pointer. Any config struct, database handle, or worker pool passed as `data` must outlive all requests and async cleanups.
- **Re-including at the same prefix** reports a duplicate-route conflict rather than replacing existing routes.
- **Empty routers:** Including a router with zero routes succeeds immediately as a no-op (after validating the prefix).

---

## Atomic Inclusion, Rollback & Limits

Both `capi_router_include` and `capi_include_router` are **all-or-nothing**:
- Duplicate shape/method conflicts (e.g., `/:id` vs `/:name` for the same method), malformed joined paths, duplicate parameter names across prefix + route, exceeded limits, or allocation failures leave the destination completely unchanged.
- `capi_include_router` deep-clones the existing app trie into a staging tree, inserts all routes with flattened middleware chains, and swaps the root pointer only when every route succeeds.
- `capi_include_router` fails with `-1` if `app` is currently frozen by an active `capi_server`.

### Limits

| Limit | Maximum | Scope |
| --- | --- | --- |
| Routes per `capi_router` | `4096` | Total routes in a single router builder (including nested children) |
| Middleware per router endpoint chain | `128` | Combined outer + inner router middleware per endpoint (separate from the app's 128 middleware limit) |
| Joined path length | `4096` bytes | After combining all prefixes + local route |
| Joined segments | `128` | After combining all prefixes + local route |
| Joined captures | `16` (`CAPI_MAX_PARAMS`) | Unique across all prefixes + local route |

---

## Composing With CLI-Generated SQLite Resources

In capi 0.5.0, every controller generated by `capi generate resource <name> ...` exports both a direct registration helper and a reusable router constructor in `resources/<name>.h`:

```c
CAPI_NODISCARD capi_router *resource_posts_router(sqlite3 *db);
CAPI_NODISCARD int resource_posts_register(capi_app *app, sqlite3 *db);
```

This lets you mount generated CRUD endpoints under a versioned prefix with custom router middleware:

```c
#include "resources/posts.h"

static int mount_v1_posts(capi_app *app, sqlite3 *db, void *auth_cfg) {
    /* Ensure table exists (or bootstrap schema explicitly), then mount router: */
    capi_router *posts = resource_posts_router(db);
    if (!posts) return -1;

    int rc = capi_router_use(posts, require_bearer, auth_cfg) ||
             capi_include_router(app, "/api/v1/posts", posts);
    capi_router_free(posts);
    return rc;
}
```

> Note: `resource_<name>_router(db)` builds only the HTTP routes and does not run the `CREATE TABLE IF NOT EXISTS` / `PRAGMA table_info` schema bootstrap that `resource_<name>_register(app, db)` executes. Run your schema initialization before mounting the router directly.

For automatic OpenAPI 3.1 documentation and interactive Swagger UI on router groups, `<capi_openapi.h>` also provides `capi_router_route_doc`, `capi_router_tag`, and `capi_router_security` (which snapshot and merge tags/security schemes atomically across nested includes). See the [OpenAPI & Swagger UI guide](openapi.md#routers-tags-and-swagger-ui-authorize-security).

## Complete Multi-File Example

See [`examples/routers/`](../examples/routers/README.md) (`users.h`, `users.c`, `main.c`) for a working multi-file module mounted under both `/api/v1` and `/api/latest` alongside an unauthenticated `/health` endpoint:

```sh
make
./build/capi_routers
curl http://127.0.0.1:8080/health
curl -H 'Authorization: Bearer local-demo' http://127.0.0.1:8080/api/v1/users/42
```
