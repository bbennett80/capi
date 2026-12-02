#include "internal.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

capi_limits capi_limits_default(void) {
    return (capi_limits){16384, 1024 * 1024, 8 * 1024 * 1024, 1024 * 1024};
}

capi_app *capi_app_new(void) {
    capi_app *app = calloc(1, sizeof(*app));
    if (app) {
        app->limits = capi_limits_default();
        atomic_init(&app->next_id, 0);
        atomic_init(&app->active_servers, 0);
    }
    return app;
}

void capi_app_free(capi_app *app) {
    if (!app) return;
    while (app->resources) {
        cp_app_resource *res = app->resources;
        app->resources = res->next;
        if (res->fn) res->fn(res->data);
        free(res);
    }
    cp_openapi_free(app->openapi);
    cp_free_node(&app->root, true);
    for (size_t i = 0; i < app->nmiddleware; ++i) free(app->middleware[i].prefix);
    free(app->middleware);
    free(app);
}

int cp_app_own(capi_app *app, void (*fn)(void *), void *data) {
    if (!app || !fn) return -1;
    cp_app_resource *res = malloc(sizeof(*res));
    if (!res) return cp_app_error(app, "out of memory");
    res->fn = fn;
    res->data = data;
    res->next = app->resources;
    app->resources = res;
    return 0;
}

void cp_app_disown(capi_app *app, void *data) {
    if (!app) return;
    cp_app_resource **slot = &app->resources;
    while (*slot) {
        if ((*slot)->data == data) {
            cp_app_resource *victim = *slot;
            *slot = victim->next;
            free(victim);
            return;
        }
        slot = &(*slot)->next;
    }
}

bool cp_app_frozen(const capi_app *app) {
    return app && atomic_load_explicit(&app->active_servers, memory_order_acquire) > 0;
}

int cp_app_error(capi_app *app, const char *message) {
    if (app && !cp_app_frozen(app)) snprintf(app->error, sizeof(app->error), "%s", message);
    return -1;
}

const char *capi_app_error(const capi_app *app) { return app ? app->error : "null app"; }

int capi_app_limits(capi_app *app, capi_limits limits) {
    if (!app || cp_app_frozen(app)) return -1;
    if (!limits.max_arena_bytes) limits.max_arena_bytes = capi_limits_default().max_arena_bytes;
    if (limits.max_header_bytes < 128 || limits.max_header_bytes > 1024 * 1024 ||
        limits.max_body_bytes > SIZE_MAX - limits.max_header_bytes ||
        !limits.max_response_bytes || limits.max_response_bytes > SIZE_MAX - limits.max_header_bytes - 1024)
        return cp_app_error(app, "invalid limits");
    app->limits = limits;
    return 0;
}

int capi_route(capi_app *app, capi_method method, const char *path, capi_handler handler, void *data) {
    return cp_route_register(app, method, path, handler, data, NULL, 0, NULL);
}

int capi_use(capi_app *app, const char *prefix, capi_handler handler, void *data) {
    if (!app || cp_app_frozen(app)) return -1;
    if (!prefix || prefix[0] != '/' || !handler || app->nmiddleware >= 128)
        return cp_app_error(app, "invalid middleware (maximum 128)");
    size_t len = strlen(prefix);
    while (len > 1 && prefix[len - 1] == '/') --len;
    char *copy = cp_copystr(prefix, len);
    if (!copy) return cp_app_error(app, "out of memory");
    if (app->nmiddleware == app->middleware_cap) {
        size_t capacity = app->middleware_cap ? app->middleware_cap * 2 : 8;
        cp_middleware *m = realloc(app->middleware, capacity * sizeof(*m));
        if (!m) { free(copy); return cp_app_error(app, "out of memory"); }
        app->middleware = m;
        app->middleware_cap = capacity;
    }
    app->middleware[app->nmiddleware++] = (cp_middleware){copy, len, handler, data};
    return 0;
}

void capi_not_found(capi_app *app, capi_handler handler, void *data) {
    if (app && !cp_app_frozen(app)) { app->not_found = handler; app->not_found_data = data; }
}

void *capi_data(const capi_ctx *ctx) { return ctx ? ctx->data : NULL; }
void *capi_state(const capi_ctx *ctx) { return ctx ? ctx->state : NULL; }
void capi_set_state(capi_ctx *ctx, void *state) { if (ctx) ctx->state = state; }
capi_str capi_request_method(const capi_ctx *ctx) { return ctx ? ctx->method : (capi_str){NULL, 0}; }
capi_str capi_target(const capi_ctx *ctx) { return ctx ? ctx->target : (capi_str){NULL, 0}; }
capi_str capi_path(const capi_ctx *ctx) { return ctx ? ctx->path : (capi_str){NULL, 0}; }
capi_str capi_query_raw(const capi_ctx *ctx) { return ctx ? ctx->query : (capi_str){NULL, 0}; }
capi_str capi_body(const capi_ctx *ctx) { return ctx ? ctx->body : (capi_str){NULL, 0}; }
capi_str capi_remote_addr(const capi_ctx *ctx) {
    return (ctx && ctx->remote_addr_len) ? (capi_str){ctx->remote_addr, ctx->remote_addr_len} : (capi_str){NULL, 0};
}
capi_input_result capi_header_next(const capi_ctx *ctx, capi_cursor *cursor, capi_str *name, capi_str *value) {
    if (name) *name = (capi_str){NULL, 0};
    if (value) *value = (capi_str){NULL, 0};
    if (!ctx || !cursor || !name || !value) return CAPI_INPUT_ARGUMENT;
    if (cursor->offset >= ctx->nheaders) return CAPI_INPUT_MISSING;
    *name = ctx->headers[cursor->offset].name;
    *value = ctx->headers[cursor->offset].value;
    ++cursor->offset;
    return CAPI_INPUT_FOUND;
}
capi_str capi_header(const capi_ctx *ctx, const char *name) {
    if (!ctx || !name) return (capi_str){NULL, 0};
    size_t len = strlen(name);
    for (size_t i = 0; i < ctx->nheaders; ++i)
        if (cp_caseeq_n(ctx->headers[i].name, name, len)) return ctx->headers[i].value;
    return (capi_str){NULL, 0};
}
capi_str capi_param(const capi_ctx *ctx, const char *name) {
    if (!ctx || !name || !ctx->route) return (capi_str){NULL, 0};
    size_t len = strlen(name);
    for (size_t i = 0; i < ctx->route->nparams; ++i)
        if (ctx->route->name_lens[i] == len && memcmp(ctx->route->names[i], name, len) == 0)
            return ctx->captures[i];
    return (capi_str){NULL, 0};
}

static const char *methods[] = {"GET", "POST", "PUT", "PATCH", "DELETE", "HEAD", "OPTIONS"};
static int method_index(capi_str method) {
    for (int i = CAPI_GET; i < CAPI_ANY; ++i) if (capi_str_eq(method, methods[i])) return i;
    return CAPI_ANY;
}

static void invoke(capi_ctx *ctx, capi_handler handler, void *data) {
    void *saved = ctx->data;
    bool used = false, *previous = ctx->next_used;
    ctx->next_used = &used;
    ctx->data = data;
    handler(ctx);
    ctx->data = saved;
    ctx->next_used = previous;
}

static void advance(capi_ctx *ctx) {
    while (ctx->next_middleware < ctx->app->nmiddleware) {
        cp_middleware *m = &ctx->app->middleware[ctx->next_middleware++];
        if (m->len != 1 && !(ctx->path.len >= m->len && memcmp(ctx->path.data, m->prefix, m->len) == 0 &&
            (ctx->path.len == m->len || ctx->path.data[m->len] == '/'))) continue;
        invoke(ctx, m->handler, m->data);
        return;
    }
    if (ctx->terminal_called) return;
    if (ctx->route && ctx->next_route_middleware < ctx->route->nmiddleware) {
        cp_binding *m = &ctx->route->middleware[ctx->next_route_middleware++];
        invoke(ctx, m->handler, m->data);
        return;
    }
    ctx->terminal_called = true;
    if (ctx->route) { invoke(ctx, ctx->route->handler, ctx->route->data); return; }
    if (ctx->matched) {
        char allow[80] = "";
        for (int i = CAPI_GET; i < CAPI_ANY; ++i) {
            if (ctx->matched->routes[i] || (i == CAPI_HEAD && ctx->matched->routes[CAPI_GET]) || i == CAPI_OPTIONS) {
                if (*allow) strcat(allow, ", ");
                strcat(allow, methods[i]);
            }
        }
        capi_set_header(ctx, "Allow", allow);
        if (capi_str_eq(ctx->method, "OPTIONS")) capi_status(ctx, 204);
        else capi_text(ctx, 405, "Method Not Allowed\n");
    } else if (ctx->app->not_found) invoke(ctx, ctx->app->not_found, ctx->app->not_found_data);
    else capi_text(ctx, 404, "Not Found\n");
}

void capi_next(capi_ctx *ctx) {
    if (!ctx || !ctx->next_used || *ctx->next_used) return;
    *ctx->next_used = true;
    advance(ctx);
}

int cp_request_begin(capi_ctx *request, capi_app *app, const char *data, size_t len,
                     cp_buf *body, size_t *consumed, size_t *scan_offset,
                     capi_server *server, void *connection, uint64_t started_ms,
                     const char *remote_addr, size_t remote_addr_len) {
    *request = (capi_ctx){0};
    capi_ctx *ctx = request;
    ctx->app = app; ctx->output = body; ctx->status = 200;
    ctx->server = server; ctx->connection = connection;
    ctx->active = true;
    ctx->started_ms = started_ms ? started_ms : cp_now_ms();
    if (remote_addr && remote_addr_len) {
        size_t copy_len = remote_addr_len < sizeof(ctx->remote_addr) - 1 ? remote_addr_len : sizeof(ctx->remote_addr) - 1;
        memcpy(ctx->remote_addr, remote_addr, copy_len);
        ctx->remote_addr[copy_len] = '\0';
        ctx->remote_addr_len = copy_len;
    }
    body->len = 0;
    int parsed = cp_parse(ctx, data, len, consumed, scan_offset);
    if (!parsed) return 0;
    cp_request_identify(ctx);
    if (parsed != 1) {
        ctx->close = true;
        *consumed = len;
        ctx->response_headers[0] = (cp_header){{"Content-Type", 12}, {"text/plain; charset=utf-8", 25}};
        ctx->nresponse_headers = 1;
        capi_status(ctx, parsed);
        capi_printf(ctx, "%s\n", cp_reason(parsed));
    } else {
        ctx->matched = cp_route_match(&app->root, ctx->path.data + 1, ctx->path.len - 1, ctx->path.len > 1, ctx->captures, 0);
        if (!ctx->matched && ctx->path.len == 1 && app->root.wildcard && cp_node_terminal(app->root.wildcard)) {
            ctx->matched = app->root.wildcard;
            ctx->captures[0] = (capi_str){ctx->path.data + 1, 0};
        }
        if (ctx->matched) {
            int method = method_index(ctx->method);
            ctx->route = method < CAPI_ANY ? ctx->matched->routes[method] : NULL;
            if (!ctx->route && method == CAPI_HEAD) ctx->route = ctx->matched->routes[CAPI_GET];
            if (!ctx->route) ctx->route = ctx->matched->routes[CAPI_ANY];
        }
        ctx->async_allowed = true;
        advance(ctx);
        ctx->async_allowed = false;
    }
    return 1;
}

static void run_cleanup(capi_ctx *ctx) {
    while (ctx->cleanup) {
        cp_cleanup *entry = ctx->cleanup;
        ctx->cleanup = entry->next;
        entry->fn(entry->data);
    }
}

void cp_request_dispose(capi_ctx *ctx) {
    if (!ctx) return;
    run_cleanup(ctx);
    cp_arena_free(ctx->arena);
    ctx->arena = NULL;
    ctx->arena_reserved = 0;
}

static int prepare_failure(capi_ctx *ctx) {
    if (!ctx->failed) return 0;
    ctx->output->len = 0;
    ctx->response_headers[0] = (cp_header){{"Content-Type", 12}, {"text/plain; charset=utf-8", 25}};
    ctx->nresponse_headers = 1;
    ctx->status = 500;
    ctx->close = true;
    if (cp_buf_append(ctx->output, "Internal Server Error\n", 22, SIZE_MAX) != CP_BUF_OK) {
        cp_fail(ctx, CAPI_ERROR_OUT_OF_MEMORY, "serialize_error", ENOMEM);
        cp_request_dispose(ctx);
        return -1;
    }
    return 0;
}

int cp_request_finish(capi_ctx *ctx, cp_buf *wire, bool *close) {
    wire->len = 0;
    run_cleanup(ctx);
    if (prepare_failure(ctx)) return -1;
    *close = ctx->close;
    int result = cp_serialize(ctx, wire);
    if (result != CP_BUF_OK) {
        cp_fail(ctx, result == CP_BUF_LIMIT ? CAPI_ERROR_RESPONSE_LIMIT : CAPI_ERROR_OUT_OF_MEMORY,
                "serialize_response", result == CP_BUF_OOM ? ENOMEM : 0);
    } else {
        ctx->response_ready = true;
    }
    cp_request_dispose(ctx);
    return result != CP_BUF_OK ? -1 : 1;
}

int cp_request_finish_parts(capi_ctx *ctx, cp_buf *head, size_t *body_length, bool *close) {
    head->len = 0;
    run_cleanup(ctx);
    if (prepare_failure(ctx)) return -1;
    *close = ctx->close;
    int result = cp_serialize_head(ctx, head, body_length);
    if (result != CP_BUF_OK) {
        cp_fail(ctx, result == CP_BUF_LIMIT ? CAPI_ERROR_RESPONSE_LIMIT : CAPI_ERROR_OUT_OF_MEMORY,
                "serialize_response", result == CP_BUF_OOM ? ENOMEM : 0);
    } else {
        ctx->response_ready = true;
    }
    cp_request_dispose(ctx);
    return result != CP_BUF_OK ? -1 : 1;
}

int cp_process(capi_app *app, const char *data, size_t len, cp_buf *body, cp_buf *wire, size_t *consumed, bool *close) {
    capi_ctx ctx;
    int parsed = cp_request_begin(&ctx, app, data, len, body, consumed, NULL, NULL, NULL, 0, NULL, 0);
    if (!parsed) return 0;
    int result = cp_request_finish(&ctx, wire, close);
    cp_request_observe(&ctx, result < 0 ? CAPI_OUTCOME_ERROR : CAPI_OUTCOME_DISPATCHED, 0, wire->len);
    return result;
}

int capi_dispatch(capi_app *app, const void *request, size_t len, capi_result *result) {
    if (!app || !request || !result) return -1;
    *result = (capi_result){0};
    cp_buf body = {0}, wire = {0};
    int status = cp_process(app, request, len, &body, &wire, &result->consumed, &result->close);
    free(body.data);
    if (status == 1) { result->data = wire.data; result->len = wire.len; }
    else free(wire.data);
    return status;
}

void capi_result_free(capi_result *result) {
    if (result) { free(result->data); *result = (capi_result){0}; }
}
