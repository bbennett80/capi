#include "internal.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void free_route(cp_route *r) {
    if (!r) return;
    for (size_t i = 0; i < r->nparams; ++i) free(r->names[i]);
    free(r->middleware);
    cp_route_doc_free(r->doc);
    free(r);
}

void cp_free_node(cp_node *node, bool root) {
    if (!node) return;
    cp_node *child = node->children;
    while (child) { cp_node *next = child->sibling; cp_free_node(child, false); child = next; }
    cp_free_node(node->param, false);
    cp_free_node(node->wildcard, false);
    for (size_t i = 0; i <= CAPI_ANY; ++i) free_route(node->routes[i]);
    free(node->literal);
    if (!root) free(node);
}

/* Setup-only copy used to make group inclusion transactional. */
static cp_route *clone_route(const cp_route *source) {
    cp_route *copy = calloc(1, sizeof(*copy));
    if (!copy) return NULL;
    copy->handler = source->handler; copy->data = source->data;
    copy->nparams = source->nparams;
    for (size_t i = 0; i < source->nparams; ++i) {
        copy->name_lens[i] = source->name_lens[i];
        copy->names[i] = cp_copystr(source->names[i], source->name_lens[i]);
        if (!copy->names[i]) goto fail;
    }
    if (source->nmiddleware) {
        copy->middleware = malloc(source->nmiddleware * sizeof(*copy->middleware));
        if (!copy->middleware) goto fail;
        memcpy(copy->middleware, source->middleware, source->nmiddleware * sizeof(*copy->middleware));
        copy->nmiddleware = source->nmiddleware;
    }
    if (source->doc) {
        copy->doc = cp_route_doc_clone(source->doc);
        if (!copy->doc) goto fail;
    }
    return copy;
fail:
    free_route(copy); return NULL;
}

static int clone_node(cp_node *copy, const cp_node *source) {
    if (source->literal) {
        copy->literal_len = source->literal_len;
        copy->literal = cp_copystr(source->literal, source->literal_len);
        if (!copy->literal) return -1;
    }
    for (size_t i = 0; i <= CAPI_ANY; ++i) if (source->routes[i]) {
        copy->routes[i] = clone_route(source->routes[i]);
        if (!copy->routes[i]) return -1;
    }
    const cp_node *branches[] = {source->param, source->wildcard};
    cp_node **slots[] = {&copy->param, &copy->wildcard};
    for (size_t i = 0; i < 2; ++i) if (branches[i]) {
        *slots[i] = calloc(1, sizeof(**slots[i]));
        if (!*slots[i] || clone_node(*slots[i], branches[i])) return -1;
    }
    cp_node **slot = &copy->children;
    for (const cp_node *child = source->children; child; child = child->sibling) {
        *slot = calloc(1, sizeof(**slot));
        if (!*slot || clone_node(*slot, child)) return -1;
        slot = &(*slot)->sibling;
    }
    return 0;
}

capi_app *cp_clone_app_routes(const capi_app *app) {
    capi_app *copy = capi_app_new();
    if (copy && clone_node(&copy->root, &app->root)) { capi_app_free(copy); return NULL; }
    return copy;
}

static int set_error(char *error, size_t cap, const char *message) {
    if (error && cap) snprintf(error, cap, "%s", message);
    return -1;
}

/* Pure, allocation-free validation shared by app and router registration. */
int cp_route_validate(capi_method method, const char *path, capi_handler handler, char *error, size_t error_cap) {
    if (!path || path[0] != '/' || !handler || method < CAPI_GET || method > CAPI_ANY)
        return set_error(error, error_cap, "route requires a method, absolute path, and handler");
    if (strlen(path) > 4096) return set_error(error, error_cap, "route is too long");
    capi_str params[CAPI_MAX_PARAMS];
    size_t nparams = 0, segments = 0;
    for (const char *p = path + 1; *p;) {
        const char *end = strchr(p, '/');
        if (!end) end = p + strlen(p);
        size_t len = (size_t)(end - p);
        if (++segments > 128 || !len)
            return set_error(error, error_cap, "invalid route pattern (use /path/:name or /path/*rest)");
        for (size_t i = 0; i < len; ++i)
            if ((unsigned char)p[i] <= 32 || (unsigned char)p[i] == 127 || p[i] == '?' || p[i] == '#')
                return set_error(error, error_cap, "invalid route pattern (use /path/:name or /path/*rest)");
        if (*p == ':' || *p == '*') {
            if (len < 2 || nparams == CAPI_MAX_PARAMS || (*p == '*' && *end))
                return set_error(error, error_cap, "invalid route pattern (use /path/:name or /path/*rest)");
            for (size_t i = 1; i < len; ++i)
                if (!((p[i] >= 'a' && p[i] <= 'z') || (p[i] >= 'A' && p[i] <= 'Z') ||
                      (p[i] >= '0' && p[i] <= '9') || p[i] == '_'))
                    return set_error(error, error_cap, "invalid route pattern (use /path/:name or /path/*rest)");
            for (size_t i = 0; i < nparams; ++i)
                if (params[i].len == len - 1 && memcmp(params[i].data, p + 1, len - 1) == 0)
                    return set_error(error, error_cap, "invalid route pattern (use /path/:name or /path/*rest)");
            params[nparams++] = (capi_str){p + 1, len - 1};
        }
        p = *end ? end + 1 : end;
    }
    return 0;
}

int cp_route_register(capi_app *app, capi_method method, const char *path, capi_handler handler,
                      void *data, const cp_binding *middleware, size_t nmiddleware,
                      const cp_route_doc *doc) {
    if (!app || cp_app_frozen(app)) return -1;
    if (cp_route_validate(method, path, handler, app->error, sizeof(app->error))) return -1;
    cp_route *route = calloc(1, sizeof(*route));
    if (!route) return cp_app_error(app, "out of memory");
    route->handler = handler;
    route->data = data;
    if (doc) {
        route->doc = cp_route_doc_clone(doc);
        if (!route->doc) goto nomem;
    }
    if (nmiddleware) {
        route->middleware = malloc(nmiddleware * sizeof(*route->middleware));
        if (!route->middleware) goto nomem;
        memcpy(route->middleware, middleware, nmiddleware * sizeof(*route->middleware));
        route->nmiddleware = nmiddleware;
    }
    for (const char *p = path + 1; *p;) {
        const char *end = strchr(p, '/');
        if (!end) end = p + strlen(p);
        size_t len = (size_t)(end - p);
        if (*p == ':' || *p == '*') {
            char *name = cp_copystr(p + 1, len - 1);
            if (!name) goto nomem;
            route->name_lens[route->nparams] = len - 1;
            route->names[route->nparams++] = name;
        }
        p = *end ? end + 1 : end;
    }
    cp_node *node = &app->root;
    cp_node **first_created = NULL;
    const char *p = path + 1;
    while (*p) {
        const char *end = strchr(p, '/');
        if (!end) end = p + strlen(p);
        size_t len = (size_t)(end - p);
        cp_node **slot;
        if (*p == ':') slot = &node->param;
        else if (*p == '*') slot = &node->wildcard;
        else {
            slot = &node->children;
            while (*slot && !((*slot)->literal_len == len && memcmp((*slot)->literal, p, len) == 0))
                slot = &(*slot)->sibling;
        }
        if (!*slot) {
            *slot = calloc(1, sizeof(**slot));
            if (!*slot) goto rollback_nomem;
            if (!first_created) first_created = slot;
            if (*p != ':' && *p != '*') {
                (*slot)->literal = cp_copystr(p, len);
                (*slot)->literal_len = len;
                if (!(*slot)->literal) goto rollback_nomem;
            }
        }
        node = *slot;
        p = *end ? end + 1 : end;
    }
    /* /a and /a/ are distinct; represent a trailing slash as an empty literal. */
    size_t path_len = strlen(path);
    if (path_len > 1 && path[path_len - 1] == '/') {
        cp_node **slot = &node->children;
        while (*slot && (*slot)->literal_len) slot = &(*slot)->sibling;
        if (!*slot) {
            *slot = calloc(1, sizeof(**slot));
            if (!*slot) goto rollback_nomem;
            if (!first_created) first_created = slot;
            (*slot)->literal = cp_copystr("", 0);
            (*slot)->literal_len = 0;
            if (!(*slot)->literal) goto rollback_nomem;
        }
        node = *slot;
    }
    if (node->routes[method]) {
        free_route(route);
        return cp_app_error(app, "duplicate route shape and method");
    }
    node->routes[method] = route;
    return 0;
rollback_nomem:
    if (first_created) { cp_free_node(*first_created, false); *first_created = NULL; }
nomem:
    free_route(route); return cp_app_error(app, "out of memory");
}

bool cp_node_terminal(const cp_node *node) {
    for (size_t i = 0; i <= CAPI_ANY; ++i) if (node->routes[i]) return true;
    return false;
}

/* Literal > parameter > wildcard, independent of registration order. */
cp_node *cp_route_match(cp_node *node, const char *p, size_t len, bool segment,
                        capi_str captures[CAPI_MAX_PARAMS], size_t n) {
    if (!segment) return cp_node_terminal(node) ? node : NULL;
    size_t end = 0;
    while (end < len && p[end] != '/') ++end;
    bool more = end < len;
    const char *rest = more ? p + end + 1 : p + end;
    size_t remaining = more ? len - end - 1 : 0;
    cp_node *found;
    for (cp_node *child = node->children; child; child = child->sibling) {
        if (child->literal_len != end || (end && memcmp(child->literal, p, end))) continue;
        found = cp_route_match(child, rest, remaining, more, captures, n);
        if (found) return found;
    }
    if (node->param && end && n < CAPI_MAX_PARAMS) {
        captures[n] = (capi_str){p, end};
        found = cp_route_match(node->param, rest, remaining, more, captures, n + 1);
        if (found) return found;
    }
    if (node->wildcard && n < CAPI_MAX_PARAMS && cp_node_terminal(node->wildcard)) {
        captures[n] = (capi_str){p, len};
        return node->wildcard;
    }
    return NULL;
}
