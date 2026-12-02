#define _POSIX_C_SOURCE 200809L
#include <capi.h>
#include <capi_openapi.h>
#include <errno.h>
#include <inttypes.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>

static _Atomic(capi_server *) active_server;
static void stop(int sig) {
    (void)sig;
    capi_server_stop(atomic_load_explicit(&active_server, memory_order_acquire));
}
static void install_signals(void (*fn)(int)) {
    struct sigaction sa = {0};
    sa.sa_handler = fn;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
}

static void health(capi_ctx *ctx) {
    capi_json(ctx, 200, "{\"status\":\"ok\"}");
}

static void greet(capi_ctx *ctx) {
    capi_str name = CAPI_STR("world"), q;
    capi_input_result r = capi_query(ctx, "name", &q);
    if (r == CAPI_INPUT_NO_MEMORY) return;
    if (r < 0) { capi_json(ctx, 400, "{\"error\":\"invalid query\"}"); return; }
    if (r == CAPI_INPUT_FOUND) name = q;
    capi_json(ctx, 200, "{\"greeting\":");
    capi_json_string(ctx, name);
    capi_write(ctx, "}", 1);
}

static void require_bearer(capi_ctx *ctx) {
    const char *expected = capi_data(ctx);
    if (!capi_str_eq(capi_header(ctx, "Authorization"), expected)) {
        capi_set_header(ctx, "WWW-Authenticate", "Bearer");
        capi_json(ctx, 401, "{\"error\":\"provide Authorization: Bearer local-demo\"}");
        return;
    }
    capi_next(ctx);
}

static void list_items(capi_ctx *ctx) {
    int64_t limit = 10;
    capi_input_result r = capi_query_i64(ctx, "limit", 1, 50, &limit);
    if (r == CAPI_INPUT_NO_MEMORY) return;
    if (r == CAPI_INPUT_MISSING) limit = 10;
    else if (r != CAPI_INPUT_FOUND) { capi_json(ctx, 400, "{\"error\":\"limit must be 1-50\"}"); return; }
    capi_json(ctx, 200, "");
    capi_printf(ctx, "[{\"id\":1,\"title\":\"Widget\",\"limit\":%" PRId64 "}]", limit);
}

static void get_item(capi_ctx *ctx) {
    int64_t id = 0;
    if (capi_param_i64(ctx, "id", 1, INT64_MAX, &id) != CAPI_INPUT_FOUND) {
        capi_json(ctx, 400, "{\"error\":\"invalid item id\"}");
        return;
    }
    if (id == 404) {
        capi_json(ctx, 404, "{\"error\":\"item not found\"}");
        return;
    }
    capi_json(ctx, 200, "");
    capi_printf(ctx, "{\"id\":%" PRId64 ",\"title\":\"Widget\"}", id);
}

static void create_item(capi_ctx *ctx) {
    capi_str title;
    capi_input_result r = capi_form(ctx, "title", &title);
    if (r == CAPI_INPUT_NO_MEMORY) return;
    if (r == CAPI_INPUT_CONTENT_TYPE) { capi_json(ctx, 415, "{\"error\":\"use application/x-www-form-urlencoded\"}"); return; }
    if (r != CAPI_INPUT_FOUND || !title.len || !capi_utf8_valid(title)) {
        capi_json(ctx, 422, "{\"error\":\"title is required\"}");
        return;
    }
    capi_set_header(ctx, "Location", "/api/v1/items/2");
    capi_json(ctx, 201, "{\"id\":2,\"title\":");
    capi_json_string(ctx, title);
    capi_write(ctx, "}", 1);
}

static capi_router *items_router_new(void) {
    capi_router *r = capi_router_new();
    if (!r) return NULL;

    const capi_openapi_field item_fields[] = {
        {.name = "id", .type = CAPI_SCHEMA_INTEGER, .format = "int64", .required = true, .example = "1"},
        {.name = "title", .type = CAPI_SCHEMA_STRING, .required = true, .min_length = 1, .max_length = 120, .example = "Widget"},
    };
    const capi_openapi_field create_fields[] = {
        {.name = "title", .type = CAPI_SCHEMA_STRING, .description = "Display name", .required = true, .min_length = 1, .max_length = 120, .example = "Widget"},
    };
    const capi_openapi_param list_params[] = {
        {.name = "limit", .in = CAPI_PARAM_QUERY, .type = CAPI_SCHEMA_INTEGER, .description = "Max items (1-50)", .has_minimum = true, .minimum = 1, .has_maximum = true, .maximum = 50, .example = "10"},
    };
    const capi_openapi_param id_params[] = {
        {.name = "id", .in = CAPI_PARAM_PATH, .type = CAPI_SCHEMA_INTEGER, .format = "int64", .description = "Positive item ID (try 404 for Not Found)", .required = true, .has_minimum = true, .minimum = 1, .example = "1"},
    };
    const capi_openapi_body create_body = {
        .description = "New item form fields",
        .content_type = "application/x-www-form-urlencoded",
        .fields = create_fields,
        .nfields = CAPI_OPENAPI_COUNT(create_fields),
        .required = true,
    };
    const capi_openapi_response list_resps[] = {
        {.status = 200, .description = "Items list", .fields = item_fields, .nfields = CAPI_OPENAPI_COUNT(item_fields), .is_array = true},
        {.status = 400, .description = "Invalid limit"},
        {.status = 401, .description = "Unauthorized"},
    };
    const capi_openapi_response show_resps[] = {
        {.status = 200, .description = "Item details", .fields = item_fields, .nfields = CAPI_OPENAPI_COUNT(item_fields)},
        {.status = 400, .description = "Invalid ID"},
        {.status = 401, .description = "Unauthorized"},
        {.status = 404, .description = "Item not found"},
    };
    const capi_openapi_response create_resps[] = {
        {.status = 201, .description = "Item created", .fields = item_fields, .nfields = CAPI_OPENAPI_COUNT(item_fields)},
        {.status = 401, .description = "Unauthorized"},
        {.status = 415, .description = "Unsupported Content-Type"},
        {.status = 422, .description = "Validation error"},
    };
    const capi_openapi_op op_list = {.summary = "List items", .params = list_params, .nparams = 1, .responses = list_resps, .nresponses = CAPI_OPENAPI_COUNT(list_resps)};
    const capi_openapi_op op_show = {.summary = "Get an item by ID", .params = id_params, .nparams = 1, .responses = show_resps, .nresponses = CAPI_OPENAPI_COUNT(show_resps)};
    const capi_openapi_op op_create = {.summary = "Create an item", .request_body = &create_body, .responses = create_resps, .nresponses = CAPI_OPENAPI_COUNT(create_resps)};

    if (capi_router_tag(r, "items") ||
        capi_router_security(r, "bearerAuth") ||
        capi_router_use(r, require_bearer, "Bearer local-demo") ||
        capi_router_route_doc(r, CAPI_GET, "", list_items, NULL, &op_list) ||
        capi_router_route_doc(r, CAPI_GET, "/:id", get_item, NULL, &op_show) ||
        capi_router_route_doc(r, CAPI_POST, "", create_item, NULL, &op_create)) {
        capi_router_free(r);
        return NULL;
    }
    return r;
}

int main(int argc, char **argv) {
    unsigned long port = 8080;
    if (argc > 2) { fputs("usage: capi_openapi [port]\n", stderr); return 1; }
    if (argc == 2) {
        char *end; errno = 0; port = strtoul(argv[1], &end, 10);
        if (errno || !*argv[1] || *end || port > 65535) { fputs("invalid port\n", stderr); return 1; }
    }

    capi_app *app = capi_app_new();
    if (!app) return 1;

    const capi_openapi_tag tags[] = {
        {.name = "general", .description = "Public greeting and health endpoints."},
        {.name = "items", .description = "Bearer-protected item operations (use token `local-demo` in Authorize)."},
    };
    const capi_openapi_security security[] = {
        {.name = "bearerAuth", .kind = CAPI_SECURITY_HTTP_BEARER, .bearer_format = "Token", .description = "Enter `local-demo` (Swagger UI adds the `Bearer ` prefix)."},
    };
    if (capi_openapi_enable(app, (capi_openapi_options){
        .title = "capi Interactive API Demo",
        .version = CAPI_VERSION,
        .description = "Automatic OpenAPI 3.1.0 + Swagger UI built with **capi** in pure C11.",
        .license_name = "MIT",
        .tags = tags,
        .ntags = CAPI_OPENAPI_COUNT(tags),
        .security = security,
        .nsecurity = CAPI_OPENAPI_COUNT(security),
    })) goto fail;

    /* Plain routes are discovered automatically without any metadata: */
    if (capi_route(app, CAPI_GET, "/health", health, NULL)) goto fail;

    /* Enriched route metadata: */
    const char *general_tags[] = {"general"};
    const capi_openapi_param greet_params[] = {
        {.name = "name", .in = CAPI_PARAM_QUERY, .type = CAPI_SCHEMA_STRING, .description = "Name to greet", .example = "Ada Lovelace"},
    };
    const capi_openapi_response greet_resps[] = {
        {.status = 200, .description = "Greeting JSON", .example_json = "{\"greeting\":\"Ada Lovelace\"}"},
        {.status = 400, .description = "Malformed query string"},
    };
    const capi_openapi_op greet_op = {
        .summary = "Say hello",
        .tags = general_tags,
        .ntags = 1,
        .params = greet_params,
        .nparams = 1,
        .responses = greet_resps,
        .nresponses = CAPI_OPENAPI_COUNT(greet_resps),
    };
    if (capi_route_doc(app, CAPI_GET, "/hello", greet, NULL, &greet_op)) goto fail;

    /* Reusable router with shared tag + bearer security + scoped middleware: */
    capi_router *items = items_router_new();
    if (!items) goto fail;
    int inc = capi_include_router(app, "/api/v1/items", items);
    capi_router_free(items);
    if (inc) goto fail;

    capi_server *server = capi_server_listen(app, (capi_server_options){.port = (uint16_t)port});
    if (!server) goto fail;
    atomic_store_explicit(&active_server, server, memory_order_release);
    install_signals(stop);
    printf("capi OpenAPI demo\n  Swagger UI:   http://127.0.0.1:%u/docs\n  OpenAPI JSON: http://127.0.0.1:%u/openapi.json\n",
           (unsigned)capi_server_port(server), (unsigned)capi_server_port(server));
    fflush(stdout);
    int result = capi_server_run(server);
    install_signals(SIG_DFL);
    atomic_store_explicit(&active_server, NULL, memory_order_release);
    capi_server_free(server);
    capi_app_free(app);
    return result ? 1 : 0;
fail:
    fprintf(stderr, "capi: %s\n", capi_app_error(app));
    capi_app_free(app);
    return 1;
}
