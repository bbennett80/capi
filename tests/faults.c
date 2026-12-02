#include "capi.h"
#include "capi_openapi.h"
#include "support.h"
#include <errno.h>

/* Only the private test library is compiled with malloc/calloc/realloc renamed.
 * Production builds keep ordinary libc allocation with no indirection. */
static size_t allocation, fail_at;
static unsigned errors, finishes, cleanups;
static bool cleanup_registered;
static capi_request_report report;
static int fail_now(void) {
    if (++allocation == fail_at) { errno = ENOMEM; return 1; }
    return 0;
}
void *cp_test_malloc(size_t bytes) { return fail_now() ? NULL : malloc(bytes); }
void *cp_test_calloc(size_t count, size_t bytes) { return fail_now() ? NULL : calloc(count, bytes); }
void *cp_test_realloc(void *pointer, size_t bytes) { return fail_now() ? NULL : realloc(pointer, bytes); }
static void error_hook(uint64_t id, const capi_error *error, void *data) {
    (void)data;
    CHECK(id != 0 && error->code == CAPI_ERROR_OUT_OF_MEMORY && error->system_error == ENOMEM);
    CHECK(error->operation && error->message); ++errors;
}
static void finish_hook(const capi_request_report *value, void *data) {
    (void)data; report = *value; ++finishes;
    CHECK(value->bytes_sent == 0);
}
static void cleanup(void *data) { CHECK(*(int *)data == 42); ++cleanups; }
static void handle(capi_ctx *ctx) {
    int *resource = capi_alloc(ctx, sizeof(*resource));
    if (!resource) return;
    *resource = 42;
    if (capi_defer(ctx, cleanup, resource)) return;
    cleanup_registered = true;
    capi_str name;
    if (capi_query(ctx, "name", &name) != CAPI_INPUT_FOUND) return;
    CHECK(capi_str_eq(name, "allocator"));
    char header[701]; memset(header, 'x', 700); header[700] = 0;
    if (capi_set_header(ctx, "X-Large", header)) return;
    /* Exercise a second arena block so multi-block arena OOM is fault-injected. */
    if (!capi_alloc(ctx, 2048)) return;
    capi_text(ctx, 200, "");
    capi_printf(ctx, "%04096d", 42);
}
static void plain(capi_ctx *ctx) { capi_text(ctx, 200, capi_data(ctx)); }
static void scoped(capi_ctx *ctx) { capi_set_header(ctx, "X-Group", "yes"); capi_next(ctx); }
static capi_app *existing_routes(void) {
    capi_app *app = capi_app_new(); CHECK(app);
    capi_router *old = capi_router_new(); CHECK(old);
    CHECK(capi_router_use(old, scoped, NULL) == 0);
    CHECK(capi_router_route(old, CAPI_GET, "/:id", plain, "old") == 0);
    CHECK(capi_include_router(app, "/old", old) == 0); capi_router_free(old);
    CHECK(capi_route(app, CAPI_GET, "/static/", plain, "slash") == 0);
    CHECK(capi_route(app, CAPI_GET, "/files/*rest", plain, "files") == 0);
    return app;
}
static void atomic_router_faults(void) {
    fail_at = 0;
    capi_router *incoming = capi_router_new(); CHECK(incoming);
    CHECK(capi_router_use(incoming, scoped, NULL) == 0);
    CHECK(capi_router_route(incoming, CAPI_GET, "/new/:id", plain, "new") == 0);
    CHECK(capi_router_route(incoming, CAPI_GET, "/more", plain, "more") == 0);
    capi_app *app = existing_routes(); allocation = 0;
    CHECK(capi_include_router(app, "/api", incoming) == 0);
    size_t baseline = allocation; capi_app_free(app);
    for (size_t i = 1; i <= baseline; ++i) {
        app = existing_routes(); allocation = 0; fail_at = i;
        CHECK(capi_include_router(app, "/api", incoming) == -1);
        CHECK(strstr(capi_app_error(app), "out of memory"));
        fail_at = 0;
        capi_result r = request_text(app, "GET /api/new/1 HTTP/1.1\r\nHost: x\r\n\r\n", 404); capi_result_free(&r);
        r = request_text(app, "GET /api/more HTTP/1.1\r\nHost: x\r\n\r\n", 404); capi_result_free(&r);
        r = request_text(app, "GET /old/1 HTTP/1.1\r\nHost: x\r\n\r\n", 200);
        CHECK(response_contains(&r, "X-Group: yes")); body_equals(&r, "old"); capi_result_free(&r);
        capi_app_free(app);
    }
    capi_router *parent = capi_router_new(); CHECK(parent); allocation = 0;
    CHECK(capi_router_include(parent, "/api", incoming) == 0);
    baseline = allocation; capi_router_free(parent);
    for (size_t i = 1; i <= baseline; ++i) {
        parent = capi_router_new(); CHECK(parent);
        CHECK(capi_router_route(parent, CAPI_GET, "/old", plain, "old") == 0);
        allocation = 0; fail_at = i;
        CHECK(capi_router_include(parent, "/api", incoming) == -1);
        CHECK(strstr(capi_router_error(parent), "out of memory")); fail_at = 0;
        app = capi_app_new(); CHECK(app); CHECK(capi_include_router(app, "", parent) == 0);
        capi_result r = request_text(app, "GET /api/new/1 HTTP/1.1\r\nHost: x\r\n\r\n", 404); capi_result_free(&r);
        r = request_text(app, "GET /old HTTP/1.1\r\nHost: x\r\n\r\n", 200); body_equals(&r, "old"); capi_result_free(&r);
        capi_router_free(parent); capi_app_free(app);
    }
    capi_router_free(incoming);
}
static void openapi_faults(void) {
    fail_at = 0;
    capi_app *app = existing_routes();
    const capi_openapi_tag tags[] = {{.name = "t", .description = "d"}};
    const capi_openapi_security sec[] = {{.name = "b", .kind = CAPI_SECURITY_HTTP_BEARER}};
    capi_openapi_options opts = {.title = "Fault API", .version = "1.0", .tags = tags, .ntags = 1, .security = sec, .nsecurity = 1};
    allocation = 0;
    CHECK(capi_openapi_enable(app, opts) == 0);
    size_t baseline = allocation;
    capi_app_free(app);
    for (size_t i = 1; i <= baseline; ++i) {
        app = existing_routes(); allocation = 0; fail_at = i;
        CHECK(capi_openapi_enable(app, opts) == -1);
        fail_at = 0;
        /* Existing routes remain intact and neither /docs nor /openapi.json leaked. */
        capi_result r = request_text(app, "GET /docs HTTP/1.1\r\nHost: x\r\n\r\n", 404); capi_result_free(&r);
        r = request_text(app, "GET /openapi.json HTTP/1.1\r\nHost: x\r\n\r\n", 404); capi_result_free(&r);
        r = request_text(app, "GET /old/1 HTTP/1.1\r\nHost: x\r\n\r\n", 200); capi_result_free(&r);
        capi_app_free(app);
    }
}
static void cors_faults(void) {
    fail_at = 0;
    const char *origins[] = {"https://example.com"};
    capi_cors_options opts = {.origins = origins, .norigins = 1};
    capi_app *app = existing_routes(); allocation = 0;
    CHECK(capi_cors_use(app, "/old", opts) == 0);
    size_t baseline = allocation; capi_app_free(app);
    for (size_t i = 1; i <= baseline; ++i) {
        app = existing_routes(); allocation = 0; fail_at = i;
        CHECK(capi_cors_use(app, "/old", opts) == -1);
        fail_at = 0;
        capi_result r = request_text(app, "GET /old/1 HTTP/1.1\r\nHost: x\r\n\r\n", 200); capi_result_free(&r);
        capi_app_free(app);
    }
}
int main(void) {
    capi_app *app = capi_app_new(); CHECK(app);
    CHECK(capi_route(app, CAPI_GET, "/", handle, NULL) == 0);
    capi_on_error(app, error_hook, NULL); capi_on_finish(app, finish_hook, NULL);
    const char request[] = "GET /?name=allocator HTTP/1.1\r\nHost: test\r\n\r\n";
    allocation = 0;
    capi_result r = request_text(app, request, 200);
    size_t baseline = allocation; CHECK(baseline > 4);
    CHECK(finishes == 1 && errors == 0 && cleanups == 1);
    /* These helpers exercise the response and keep the support assertions live. */
    CHECK(response_body_view(&r).len == 4096);
    capi_result_free(&r);
    for (size_t i = 1; i <= baseline + 1; ++i) {
        fail_at = i; allocation = errors = finishes = cleanups = 0;
        cleanup_registered = false;
        int rc = capi_dispatch(app, request, sizeof(request) - 1, &r);
        CHECK(finishes == 1 && cleanups == (cleanup_registered ? 1U : 0U));
        if (allocation < fail_at) {
            CHECK(rc == 1 && errors == 0 && report.status == 200);
        } else {
            CHECK(errors == 1 && report.error.code == CAPI_ERROR_OUT_OF_MEMORY);
            if (rc == 1) {
                CHECK(report.status == 500 && report.outcome == CAPI_OUTCOME_DISPATCHED);
                body_equals(&r, "Internal Server Error\n");
            } else {
                CHECK(rc == -1 && report.status == 0 && report.outcome == CAPI_OUTCOME_ERROR);
                CHECK(r.data == NULL && report.response_bytes == 0);
            }
        }
        capi_result_free(&r);
    }
    fail_at = 0; capi_app_free(app);
    atomic_router_faults();
    openapi_faults();
    cors_faults();
    printf("allocation faults: %u checks passed\n", checks); return 0;
}
