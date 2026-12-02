#include "internal.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { MAX_ROUTER_ROUTES = 4096, MAX_ROUTER_MIDDLEWARE = 128, MAX_ROUTER_TAGS = 16 };
typedef struct router_route {
    struct router_route *next;
    char *path;
    capi_method method;
    capi_handler handler;
    void *data;
    cp_binding *middleware; /* snapshot of included inner groups */
    size_t nmiddleware;
    cp_route_doc *doc;
} router_route;
struct capi_router {
    router_route *first, *last;
    size_t nroutes;
    cp_binding middleware[MAX_ROUTER_MIDDLEWARE];
    size_t nmiddleware;
    char *tags[MAX_ROUTER_TAGS];
    size_t ntags;
    char *security_scheme;
    char error[160];
};
static int fail(char error[160], const char *message) {
    snprintf(error, 160, "%s", message); return -1;
}
capi_router *capi_router_new(void) { return calloc(1, sizeof(capi_router)); }
static void free_routes(router_route *route) {
    while (route) {
        router_route *next = route->next;
        free(route->path); free(route->middleware); cp_route_doc_free(route->doc);
        free(route); route = next;
    }
}
void capi_router_free(capi_router *router) {
    if (!router) return;
    free_routes(router->first);
    for (size_t i = 0; i < router->ntags; ++i) free(router->tags[i]);
    free(router->security_scheme);
    free(router);
}
const char *capi_router_error(const capi_router *router) { return router ? router->error : "null router"; }

/* Share the core's pattern validation directly, with no temporary allocation. */
static int validate(char error[160], capi_method method, const char *path, capi_handler handler) {
    if (!path) return fail(error, "route path must not be NULL");
    return cp_route_validate(method, *path ? path : "/", handler, error, 160);
}
static void unused_handler(capi_ctx *ctx) { (void)ctx; }
static int validate_prefix(char error[160], const char *prefix) {
    if (!prefix) return fail(error, "router prefix must not be NULL (use an empty string for root)");
    size_t len = strlen(prefix);
    if (len > 1 && prefix[len - 1] == '/') return fail(error, "router prefix must not end with a slash");
    for (size_t i = 0; i < len; ++i)
        if (prefix[i] == '*' && (!i || prefix[i - 1] == '/')) return fail(error, "router prefix cannot contain a catch-all");
    return validate(error, CAPI_GET, prefix, unused_handler);
}
static char *join(char error[160], const char *prefix, const char *path) {
    if (!strcmp(prefix, "/")) prefix = "";
    size_t a = strlen(prefix), b = strlen(path);
    if (a > 4096 || b > 4096 - a) { fail(error, "combined route path is too long"); return NULL; }
    char *result = malloc(a + b + 1);
    if (!result) { fail(error, "out of memory"); return NULL; }
    memcpy(result, prefix, a); memcpy(result + a, path, b + 1); return result;
}
/* Empty base and slash remain distinct in a builder; parameter names do not
 * distinguish route shapes, just as in the core trie. */
static bool same_shape(const char *a, const char *b) {
    const char *p = a, *q = b;
    while (*p && *q) {
        bool segment = p == a || p[-1] == '/';
        if (segment && (*p == ':' || *p == '*') && *p == *q) {
            while (*p && *p != '/') ++p;
            while (*q && *q != '/') ++q;
        } else {
            if (*p++ != *q++) return false;
        }
    }
    return *p == *q;
}
static bool conflict(const capi_router *router, capi_method method, const char *path) {
    for (const router_route *r = router->first; r; r = r->next)
        if (r->method == method && same_shape(r->path, path)) return true;
    return false;
}
static router_route *copy_entry(char error[160], const char *path, capi_method method,
                                 capi_handler handler, void *data, const cp_binding *chain, size_t n) {
    router_route *r = calloc(1, sizeof(*r));
    if (!r) { fail(error, "out of memory"); return NULL; }
    r->path = malloc(strlen(path) + 1);
    if (!r->path) goto nomem;
    strcpy(r->path, path);
    if (n) {
        r->middleware = malloc(n * sizeof(*r->middleware));
        if (!r->middleware) goto nomem;
        memcpy(r->middleware, chain, n * sizeof(*r->middleware));
    }
    r->method = method; r->handler = handler; r->data = data; r->nmiddleware = n;
    return r;
nomem:
    free_routes(r); fail(error, "out of memory"); return NULL;
}
static void append(capi_router *router, router_route *route) {
    if (router->last) router->last->next = route;
    else router->first = route;
    router->last = route; ++router->nroutes;
}
int capi_router_route(capi_router *router, capi_method method, const char *path, capi_handler handler, void *data) {
    return capi_router_route_doc(router, method, path, handler, data, NULL);
}
int capi_router_route_doc(capi_router *router, capi_method method, const char *path,
                          capi_handler handler, void *data, const capi_openapi_op *doc) {
    if (!router) return -1;
    if (validate(router->error, method, path, handler)) return -1;
    if (router->nroutes == MAX_ROUTER_ROUTES) return fail(router->error, "router route limit exceeded (4096)");
    if (conflict(router, method, path)) return fail(router->error, "duplicate route shape and method in router");
    cp_route_doc *copied_doc = NULL;
    if (doc) {
        copied_doc = cp_route_doc_copy(doc, router->error, sizeof(router->error));
        if (!copied_doc) return -1;
    }
    router_route *r = copy_entry(router->error, path, method, handler, data, NULL, 0);
    if (!r) { cp_route_doc_free(copied_doc); return -1; }
    r->doc = copied_doc;
    append(router, r); return 0;
}
int capi_router_use(capi_router *router, capi_handler handler, void *data) {
    if (!router) return -1;
    if (!handler) return fail(router->error, "router middleware requires a handler");
    if (router->nmiddleware == MAX_ROUTER_MIDDLEWARE) return fail(router->error, "router middleware limit exceeded (128)");
    for (const router_route *r = router->first; r; r = r->next)
        if (r->nmiddleware + router->nmiddleware >= MAX_ROUTER_MIDDLEWARE)
            return fail(router->error, "combined router middleware limit exceeded (128)");
    router->middleware[router->nmiddleware++] = (cp_binding){handler, data}; return 0;
}
int capi_router_tag(capi_router *router, const char *tag) {
    if (!router) return -1;
    if (!tag || !*tag || !capi_utf8_valid(capi_str_from(tag)))
        return fail(router->error, "router tag must be a non-empty valid UTF-8 string");
    for (size_t i = 0; i < router->ntags; ++i)
        if (!strcmp(router->tags[i], tag)) return 0;
    if (router->ntags == MAX_ROUTER_TAGS)
        return fail(router->error, "router tag limit exceeded (16)");
    char *copy = cp_copystr(tag, strlen(tag));
    if (!copy) return fail(router->error, "out of memory");
    router->tags[router->ntags++] = copy;
    return 0;
}
int capi_router_security(capi_router *router, const char *scheme) {
    if (!router) return -1;
    if (!scheme || !*scheme || !capi_utf8_valid(capi_str_from(scheme)))
        return fail(router->error, "router security scheme must be a non-empty valid UTF-8 string");
    char *copy = cp_copystr(scheme, strlen(scheme));
    if (!copy) return fail(router->error, "out of memory");
    free(router->security_scheme);
    router->security_scheme = copy;
    return 0;
}
int capi_router_include(capi_router *parent, const char *prefix, const capi_router *child) {
    if (!parent) return -1;
    if (!child || parent == child) return fail(parent->error, "include requires a distinct child router");
    if (validate_prefix(parent->error, prefix)) return -1;
    if (child->nroutes > MAX_ROUTER_ROUTES - parent->nroutes) return fail(parent->error, "router route limit exceeded (4096)");
    capi_router pending = {0};
    for (const router_route *r = child->first; r; r = r->next) {
        size_t n = child->nmiddleware + r->nmiddleware;
        if (n + parent->nmiddleware > MAX_ROUTER_MIDDLEWARE) {
            fail(parent->error, "combined router middleware limit exceeded (128)"); goto error;
        }
        cp_binding chain[MAX_ROUTER_MIDDLEWARE];
        memcpy(chain, child->middleware, child->nmiddleware * sizeof(*chain));
        if (r->nmiddleware) memcpy(chain + child->nmiddleware, r->middleware, r->nmiddleware * sizeof(*chain));
        char *path = join(parent->error, prefix, r->path);
        if (!path) goto error;
        if (validate(parent->error, r->method, path, r->handler)) { free(path); goto error; }
        if (conflict(parent, r->method, path) || conflict(&pending, r->method, path)) {
            fail(parent->error, "duplicate route shape and method in router include"); free(path); goto error;
        }
        cp_route_doc *merged_doc = NULL;
        if (r->doc || child->ntags || child->security_scheme) {
            merged_doc = cp_route_doc_merge_router(r->doc, (const char *const *)child->tags,
                                                   child->ntags, child->security_scheme);
            if (!merged_doc) { free(path); fail(parent->error, "out of memory"); goto error; }
        }
        router_route *copy = copy_entry(parent->error, path, r->method, r->handler, r->data, chain, n);
        free(path);
        if (!copy) { cp_route_doc_free(merged_doc); goto error; }
        copy->doc = merged_doc;
        append(&pending, copy);
    }
    if (pending.first) {
        if (parent->last) parent->last->next = pending.first;
        else parent->first = pending.first;
        parent->last = pending.last; parent->nroutes += pending.nroutes;
    }
    return 0;
error:
    free_routes(pending.first); return -1;
}
int capi_include_router(capi_app *app, const char *prefix, const capi_router *router) {
    if (!app || cp_app_frozen(app)) return -1;
    if (!router) return fail(app->error, "include requires a router");
    if (validate_prefix(app->error, prefix)) return -1;
    if (!router->nroutes) return 0;
    capi_app *pending = cp_clone_app_routes(app);
    if (!pending) return fail(app->error, "out of memory");
    for (const router_route *r = router->first; r; r = r->next) {
        cp_binding chain[MAX_ROUTER_MIDDLEWARE];
        memcpy(chain, router->middleware, router->nmiddleware * sizeof(*chain));
        if (r->nmiddleware) memcpy(chain + router->nmiddleware, r->middleware, r->nmiddleware * sizeof(*chain));
        char *path = join(app->error, prefix, r->path);
        if (!path) goto error;
        cp_route_doc *merged_doc = NULL;
        if (r->doc || router->ntags || router->security_scheme) {
            merged_doc = cp_route_doc_merge_router(r->doc, (const char *const *)router->tags,
                                                   router->ntags, router->security_scheme);
            if (!merged_doc) { free(path); fail(app->error, "out of memory"); goto error; }
        }
        int rc = cp_route_register(pending, r->method, *path ? path : "/", r->handler, r->data,
                                   chain, router->nmiddleware + r->nmiddleware, merged_doc);
        cp_route_doc_free(merged_doc);
        free(path);
        if (rc) { fail(app->error, capi_app_error(pending)); goto error; }
    }
    cp_node old = app->root; app->root = pending->root; pending->root = old;
    capi_app_free(pending); return 0;
error:
    capi_app_free(pending); return -1;
}
