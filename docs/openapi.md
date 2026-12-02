# OpenAPI 3.1 & Interactive Swagger UI

Inspired by [FastAPI's automatic interactive API documentation](https://fastapi.tiangolo.com/), `capi` includes built-in **OpenAPI 3.1.0** schema generation and **Swagger UI** directly in the dependency-free core library (`capi::capi`).

- **Header:** [`include/capi_openapi.h`](../include/capi_openapi.h) (installed alongside `<capi.h>` and `<capi_async.h>`)
- **Link target:** `capi::capi` (no extra CMake component or external dependency required)
- **Runnable example:** [`examples/openapi.c`](../examples/openapi.c) (`make && ./build/capi_openapi`)

---

## Quick Start (Zero-Boilerplate Auto-Discovery)

Include `<capi_openapi.h>` and call `capi_openapi_enable(app, ...)`. Every route registered on `app` — whether before or after `capi_openapi_enable`, via `capi_route`, `capi_include_router`, or CLI-generated CRUD resources — is discovered automatically from the segment trie:

```c
#include <capi.h>
#include <capi_openapi.h>
#include <stdio.h>

static void health(capi_ctx *ctx) {
    capi_json(ctx, 200, "{\"status\":\"ok\"}");
}

static void get_user(capi_ctx *ctx) {
    capi_str id = capi_param(ctx, "id");
    capi_json(ctx, 200, "{\"id\":");
    capi_json_string(ctx, id);
    capi_write(ctx, "}", 1);
}

int main(void) {
    capi_app *app = capi_app_new();
    if (!app) return 1;

    if (capi_openapi_enable(app, (capi_openapi_options){
            .title = "My Service API",
            .version = "1.0.0",
        }) ||
        capi_route(app, CAPI_GET, "/health", health, NULL) ||
        capi_route(app, CAPI_GET, "/users/:id", get_user, NULL)) {
        fprintf(stderr, "setup failed: %s\n", capi_app_error(app));
        capi_app_free(app);
        return 1;
    }

    capi_server *server = capi_server_listen(app, (capi_server_options){.port = 8080});
    if (!server) { capi_app_free(app); return 1; }
    printf("Swagger UI:   http://127.0.0.1:%u/docs\n", (unsigned)capi_server_port(server));
    printf("OpenAPI JSON: http://127.0.0.1:%u/openapi.json\n", (unsigned)capi_server_port(server));
    int rc = capi_server_run(server);
    capi_server_free(server);
    capi_app_free(app);
    return rc ? 1 : 0;
}
```

Open **`http://127.0.0.1:8080/docs`** in your browser to explore endpoints and test live requests with **"Try it out"**, or fetch the raw schema at **`http://127.0.0.1:8080/openapi.json`**.

### What Automatic Discovery Generates
- **Path conversion:** `/users/:id` becomes `/users/{id}`, and `/files/*rest` becomes `/files/{rest}`. Trailing slashes (`/users/`) are preserved verbatim.
- **Automatic path parameters:** Every `:param` and `*catch_all` capture is automatically emitted as a required `in: "path"` string parameter unless enriched by a matching `CAPI_PARAM_PATH` entry in `capi_openapi_op`.
- **`CAPI_ANY` expansion:** Expands to every standard HTTP method (`get`, `post`, `put`, `patch`, `delete`, `head`, `options`) not explicitly overridden on the same route node.
- **Default response:** Routes without explicit `responses` emit `"200": {"description": "Successful Response"}`.
- **Self-exclusion:** `/docs` and `/openapi.json` are automatically excluded from the generated schema (`exclude = true`).
- **Deterministic output:** Paths and HTTP methods are sorted lexicographically for stable diffs and tests.

---

## Complete API Reference

```c
#include <capi_openapi.h>

#define CAPI_OPENAPI_COUNT(array) (sizeof(array) / sizeof((array)[0]))

CAPI_NODISCARD int capi_openapi_enable(capi_app *app, capi_openapi_options options);

CAPI_NODISCARD int capi_route_doc(capi_app *app, capi_method method, const char *path,
                                  capi_handler handler, void *data,
                                  const capi_openapi_op *doc);

CAPI_NODISCARD int capi_router_route_doc(capi_router *router, capi_method method,
                                         const char *path, capi_handler handler,
                                         void *data, const capi_openapi_op *doc);

CAPI_NODISCARD int capi_router_tag(capi_router *router, const char *tag);
CAPI_NODISCARD int capi_router_security(capi_router *router, const char *scheme);

CAPI_NODISCARD char *capi_openapi_json(const capi_app *app, size_t *out_len);
```

### Ownership & Freeze Semantics
- **All setup metadata is deep-copied:** Strings, arrays, fields, parameters, responses, tags, servers, and security schemes may live on the stack during setup and be discarded immediately after `capi_openapi_enable`, `capi_route_doc`, or `capi_router_route_doc` returns.
- **Atomic enable:** `capi_openapi_enable` mounts `openapi_url` and `docs_url` atomically via a staging router; route conflicts or allocation failures leave `app` completely unchanged. Calling `capi_openapi_enable` twice on the same app returns `-1`.
- **Live-app freeze & thread safety:** `capi_openapi_enable` and `capi_route_doc` fail cleanly with `-1` while any `capi_server` is attached to `app`. At serving time, both `/openapi.json` and `/docs` read only immutable app/trie state, making them safe across multiple server threads sharing one frozen `capi_app`.
- **Zero overhead when unused:** Applications that never include `<capi_openapi.h>` or attach route docs incur zero extra heap allocations and zero hot-path overhead.

---

## Rich Operation Metadata (`capi_route_doc`)

Use `capi_route_doc` to add summaries, Markdown descriptions, `operationId`, tags, typed parameters (`CAPI_PARAM_PATH`, `CAPI_PARAM_QUERY`, `CAPI_PARAM_HEADER`, `CAPI_PARAM_COOKIE`), request bodies (`fields` or validated `schema_json`), multiple typed responses, deprecation flags, or `exclude = true` (equivalent to FastAPI's `include_in_schema=False`).

```c
static void register_orders(capi_app *app) {
    const char *tags[] = {"orders"};
    const capi_openapi_param params[] = {
        {
            .name = "org",
            .in = CAPI_PARAM_PATH,
            .type = CAPI_SCHEMA_STRING,
            .description = "Organization slug",
            .min_length = 2,
            .max_length = 32,
            .example = "acme",
        },
        {
            .name = "dry_run",
            .in = CAPI_PARAM_QUERY,
            .type = CAPI_SCHEMA_BOOLEAN,
            .description = "Validate without creating an order",
        },
        {
            .name = "X-Idempotency-Key",
            .in = CAPI_PARAM_HEADER,
            .type = CAPI_SCHEMA_STRING,
            .required = true,
        },
    };
    const capi_openapi_field order_fields[] = {
        {.name = "sku", .type = CAPI_SCHEMA_STRING, .required = true, .min_length = 1, .max_length = 64, .example = "WIDGET-1"},
        {.name = "quantity", .type = CAPI_SCHEMA_INTEGER, .format = "int64", .required = true, .example = "3"},
    };
    const capi_openapi_body body = {
        .description = "URL-encoded order form",
        .content_type = "application/x-www-form-urlencoded",
        .fields = order_fields,
        .nfields = CAPI_OPENAPI_COUNT(order_fields),
        .required = true,
    };
    const capi_openapi_response responses[] = {
        {.status = 201, .description = "Order created", .fields = order_fields, .nfields = CAPI_OPENAPI_COUNT(order_fields)},
        {.status = 422, .description = "Validation error", .schema_json = "{\"type\":\"object\",\"properties\":{\"error\":{\"type\":\"string\"}}}"},
    };
    const capi_openapi_op op = {
        .summary = "Create an order",
        .description = "Creates a new order inside the specified **organization**.",
        .operation_id = "create_order",
        .tags = tags,
        .ntags = CAPI_OPENAPI_COUNT(tags),
        .params = params,
        .nparams = CAPI_OPENAPI_COUNT(params),
        .request_body = &body,
        .responses = responses,
        .nresponses = CAPI_OPENAPI_COUNT(responses),
    };

    if (capi_route_doc(app, CAPI_POST, "/orgs/:org/orders", create_order, NULL, &op)) {
        /* Handle error; inspect capi_app_error(app). */
    }
}
```

### Schema Validation & Response Details
- Supported `capi_schema_type` values: `CAPI_SCHEMA_STRING` (default `0`), `CAPI_SCHEMA_INTEGER`, `CAPI_SCHEMA_NUMBER`, `CAPI_SCHEMA_BOOLEAN`, `CAPI_SCHEMA_ARRAY`, and `CAPI_SCHEMA_OBJECT`.
- `schema_json` (must be a valid RFC 8259 JSON object) and `example_json` (must be any valid RFC 8259 JSON value) are strictly validated at registration time so malformed JSON cannot break `/openapi.json`.
- If `response.description` is `NULL`, capi emits the standard HTTP reason phrase (e.g., `"Created"`, `"No Content"`, `"Not Found"`).
- Set `response.is_array = true` with `fields` to emit `{"type":"array","items":{"type":"object",...}}`.
- Statuses `204` and `304` automatically omit `content`.
- Setting `op.exclude = true` hides an internal/debug route from OpenAPI while still serving it normally.

---

## Routers, Tags, and Swagger UI Authorize Security

Just like FastAPI's `APIRouter(tags=[...])`, routers can attach shared tags (`capi_router_tag`, up to 16 tags) and a shared security scheme (`capi_router_security`) to every route in the group:

```c
/* 1. Declare security schemes in capi_openapi_enable: */
const capi_openapi_security security[] = {
    {
        .name = "bearerAuth",
        .kind = CAPI_SECURITY_HTTP_BEARER,
        .bearer_format = "JWT",
        .description = "Paste your bearer token (Swagger UI adds the Bearer prefix).",
    },
    {
        .name = "apiKey",
        .kind = CAPI_SECURITY_API_KEY_HEADER,
        .param_name = "X-API-Key",
    },
};

/* 2. Tag and protect a reusable router: */
capi_router *items = capi_router_new();
if (!items ||
    capi_router_tag(items, "items") ||
    capi_router_security(items, "bearerAuth") ||
    capi_router_use(items, require_bearer, "Bearer local-demo") ||
    capi_router_route_doc(items, CAPI_GET, "", list_items, NULL, &list_op) ||
    capi_router_route_doc(items, CAPI_GET, "/:id", show_item, NULL, &show_op)) {
    /* handle error */
}
```

When included in nested routers (`capi_router_include`) or an app (`capi_include_router`), outer router tags prepend inner/route tags (deduplicated), and a route's own `security_scheme` overrides the router default if set. Clicking **Authorize** in Swagger UI attaches the configured header/query/cookie automatically to every **"Try it out"** request.

Supported `capi_security_kind` values:
- `CAPI_SECURITY_HTTP_BEARER` (`type: "http", scheme: "bearer"`)
- `CAPI_SECURITY_HTTP_BASIC` (`type: "http", scheme: "basic"`)
- `CAPI_SECURITY_API_KEY_HEADER` (`type: "apiKey", in: "header"`)
- `CAPI_SECURITY_API_KEY_QUERY` (`type: "apiKey", in: "query"`)
- `CAPI_SECURITY_API_KEY_COOKIE` (`type: "apiKey", in: "cookie"`)

---

## Custom URLs, Self-Hosted Assets & Production Mode

`capi_openapi_options` mirrors FastAPI's flexible URL and asset configuration:

| Option | Default | Behavior |
| --- | --- | --- |
| `openapi_url` | `"/openapi.json"` | Custom path, or `""` to disable the HTTP schema endpoint |
| `docs_url` | `"/docs"` | Custom path, or `""` to disable Swagger UI (cannot be non-empty when `openapi_url` is `""`) |
| `swagger_js_url` | `https://cdn.jsdelivr.net/npm/swagger-ui-dist@5/swagger-ui-bundle.js` | Override with a pinned version or self-hosted `/static/swagger-ui-bundle.js` |
| `swagger_css_url` | `https://cdn.jsdelivr.net/npm/swagger-ui-dist@5/swagger-ui.css` | Override with a pinned version or self-hosted `/static/swagger-ui.css` |
| `swagger_favicon_url` | `NULL` (omitted) | Optional custom favicon URL (`https://`, `http://`, or relative `/...`) |
| `disable_try_it_out` | `false` | When `true`, configures Swagger UI with `supportedSubmitMethods: []` (read-only docs) |

Asset URLs must use `https://`, `http://`, or a relative single-slash path (`/assets/...`); protocol-relative (`//...`), `javascript:`, and control characters are rejected. Titles and URLs are HTML-escaped and `<script>`-escaped to prevent XSS.

### Example: Disabling Docs in Production & Exporting `openapi.json` Offline

```c
/* Configure metadata without exposing /docs or /openapi.json over HTTP: */
if (capi_openapi_enable(app, (capi_openapi_options){
        .title = "Production API",
        .version = "2.1.0",
        .openapi_url = "",
        .docs_url = "",
    })) {
    return 1;
}

/* Export the OpenAPI 3.1.0 JSON string directly (works with or without HTTP docs): */
size_t len = 0;
char *spec = capi_openapi_json(app, &len);
if (spec) {
    fwrite(spec, 1, len, stdout);
    free(spec);
}
```

---

## CLI SQLite CRUD Integration

Projects created with `capi new my-api --sqlite` enable OpenAPI and Swagger UI automatically in `main.c` (`/docs` and `/openapi.json`), and every controller generated by `capi generate resource <name> ...` automatically tags its router with `<name>` and documents all six CRUD endpoints (`GET`, `POST`, `PUT`, `PATCH`, `DELETE`), pagination query parameters, URL-encoded form fields with length/type constraints, and HTTP status codes.

Because Swagger UI runs on the same `http://127.0.0.1:<port>` origin as the generated server, its **"Try it out"** requests pass the starter's `Origin` check out of the box.

## Running the Interactive Demo

```sh
make
./build/capi_openapi
# Open http://127.0.0.1:8080/docs in your browser.
# Click "Authorize" and enter "local-demo" to test the /api/v1/items endpoints.
```
