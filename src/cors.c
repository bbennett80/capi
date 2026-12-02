#include "internal.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { CORS_MAX_ITEMS = 64 };

typedef struct {
    char **origins;
    size_t norigins;
    bool wildcard;
    char *methods;
    char *headers;
    char *expose_headers;
    char max_age[24];
    bool has_max_age;
    bool allow_credentials;
} cors_config;

static void free_cors(void *ptr) {
    cors_config *cfg = ptr;
    if (!cfg) return;
    if (cfg->origins) {
        for (size_t i = 0; i < cfg->norigins; ++i) free(cfg->origins[i]);
        free(cfg->origins);
    }
    free(cfg->methods);
    free(cfg->headers);
    free(cfg->expose_headers);
    free(cfg);
}

static bool valid_header_item(const char *s) {
    if (!s || !*s) return false;
    for (const char *p = s; *p; ++p) {
        unsigned char c = (unsigned char)*p;
        if (c < 0x20 || c >= 0x7f) return false;
    }
    return true;
}

static char *join_list(const char *const *items, size_t count, const char *fallback, bool *invalid) {
    if (!count) return fallback ? cp_copystr(fallback, strlen(fallback)) : NULL;
    if (!items || count > CORS_MAX_ITEMS) { *invalid = true; return NULL; }
    size_t total = 0;
    for (size_t i = 0; i < count; ++i) {
        if (!valid_header_item(items[i])) { *invalid = true; return NULL; }
        size_t len = strlen(items[i]);
        if (total > SIZE_MAX - len - 2) { *invalid = true; return NULL; }
        total += len + (i ? 2 : 0);
    }
    char *out = malloc(total + 1);
    if (!out) return NULL;
    size_t pos = 0;
    for (size_t i = 0; i < count; ++i) {
        if (i) { out[pos++] = ','; out[pos++] = ' '; }
        size_t len = strlen(items[i]);
        memcpy(out + pos, items[i], len);
        pos += len;
    }
    out[pos] = '\0';
    return out;
}

static const char *match_origin(const cors_config *cfg, capi_str origin) {
    if (cfg->wildcard) return "*";
    for (size_t i = 0; i < cfg->norigins; ++i) {
        if (capi_str_eq(origin, cfg->origins[i])) return cfg->origins[i];
    }
    return NULL;
}

static void cors_middleware(capi_ctx *ctx) {
    const cors_config *cfg = capi_data(ctx);
    capi_str origin = capi_header(ctx, "Origin");
    if (!origin.len) {
        capi_next(ctx);
        return;
    }
    if (!cfg->wildcard) capi_add_header(ctx, "Vary", "Origin");
    const char *allowed = match_origin(cfg, origin);
    bool preflight = capi_str_eq(capi_request_method(ctx), "OPTIONS") &&
                     capi_header(ctx, "Access-Control-Request-Method").len > 0;
    if (!allowed) {
        if (preflight) {
            capi_status(ctx, 403);
            return;
        }
        capi_next(ctx);
        return;
    }
    capi_set_header(ctx, "Access-Control-Allow-Origin", allowed);
    if (cfg->allow_credentials) capi_set_header(ctx, "Access-Control-Allow-Credentials", "true");
    if (preflight) {
        capi_add_header(ctx, "Vary", "Access-Control-Request-Method");
        capi_add_header(ctx, "Vary", "Access-Control-Request-Headers");
        if (cfg->methods) capi_set_header(ctx, "Access-Control-Allow-Methods", cfg->methods);
        if (cfg->headers) capi_set_header(ctx, "Access-Control-Allow-Headers", cfg->headers);
        if (cfg->has_max_age) capi_set_header(ctx, "Access-Control-Max-Age", cfg->max_age);
        capi_status(ctx, 204);
        return;
    }
    if (cfg->expose_headers) capi_set_header(ctx, "Access-Control-Expose-Headers", cfg->expose_headers);
    capi_next(ctx);
}

int capi_cors_use(capi_app *app, const char *prefix, capi_cors_options options) {
    if (!app || cp_app_frozen(app)) return -1;
    if (!prefix || prefix[0] != '/') return cp_app_error(app, "CORS prefix must start with '/'");
    if (!options.norigins || !options.origins || options.norigins > CORS_MAX_ITEMS)
        return cp_app_error(app, "CORS requires 1 to 64 allowed origins");
    if (app->nmiddleware >= 128)
        return cp_app_error(app, "invalid middleware (maximum 128)");

    cors_config *cfg = calloc(1, sizeof(*cfg));
    if (!cfg) return cp_app_error(app, "out of memory");
    cfg->allow_credentials = options.allow_credentials;
    if (options.max_age > 0) {
        snprintf(cfg->max_age, sizeof(cfg->max_age), "%u", options.max_age);
        cfg->has_max_age = true;
    }
    cfg->origins = calloc(options.norigins, sizeof(*cfg->origins));
    if (!cfg->origins) goto nomem;
    for (size_t i = 0; i < options.norigins; ++i) {
        const char *o = options.origins[i];
        if (!valid_header_item(o) || strchr(o, ' ') || strchr(o, '\t')) {
            free_cors(cfg);
            return cp_app_error(app, "invalid CORS origin");
        }
        if (strcmp(o, "*") == 0) {
            if (options.allow_credentials) {
                free_cors(cfg);
                return cp_app_error(app, "CORS wildcard '*' cannot be used with allow_credentials");
            }
            cfg->wildcard = true;
        }
        cfg->origins[i] = cp_copystr(o, strlen(o));
        if (!cfg->origins[i]) goto nomem;
        cfg->norigins = i + 1;
    }

    bool invalid = false;
    cfg->methods = join_list(options.methods, options.nmethods,
                             "GET, POST, PUT, PATCH, DELETE, OPTIONS", &invalid);
    if (invalid) { free_cors(cfg); return cp_app_error(app, "invalid CORS methods"); }
    if (!cfg->methods) goto nomem;

    cfg->headers = join_list(options.headers, options.nheaders,
                             "Content-Type, Authorization", &invalid);
    if (invalid) { free_cors(cfg); return cp_app_error(app, "invalid CORS headers"); }
    if (!cfg->headers) goto nomem;

    if (options.nexpose_headers) {
        cfg->expose_headers = join_list(options.expose_headers, options.nexpose_headers, NULL, &invalid);
        if (invalid) { free_cors(cfg); return cp_app_error(app, "invalid CORS expose_headers"); }
        if (!cfg->expose_headers) goto nomem;
    }

    if (cp_app_own(app, free_cors, cfg)) { free_cors(cfg); return -1; }
    if (capi_use(app, prefix, cors_middleware, cfg)) {
        cp_app_disown(app, cfg);
        free_cors(cfg);
        return -1;
    }
    return 0;
nomem:
    free_cors(cfg);
    return cp_app_error(app, "out of memory");
}
