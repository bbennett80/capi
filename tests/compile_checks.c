#include "capi.h"
#include "capi_openapi.h"
#include "capi_template.h"
#ifdef CHECK_WORKERS
#include "capi_workers.h"
#endif
#ifdef CHECK_SQLITE
#include "capi_sqlite.h"
#endif
static void handler(capi_ctx *ctx) { capi_text(ctx, 200, "ok"); }
static void cleanup(void *data) { (void)data; }
#ifdef CHECK_WORKERS
static void work(capi_job *job, void *state, void *data) { (void)job; (void)state; (void)data; }
static void done(capi_ctx *ctx, void *data) { (void)data; handler(ctx); }
#endif
void compile_check(capi_app *app, capi_ctx *ctx) {
    capi_str out;
    int64_t number;
    capi_cursor cursor = {0};
    capi_result res;
#if CHECK_CASE == 1
    capi_printf(ctx, "%d", "wrong type");
#elif CHECK_CASE == 2
    capi_route(app, CAPI_GET, "/", handler, NULL);
#elif CHECK_CASE == 3
    capi_work_submit(ctx, NULL, work, done, NULL);
#elif CHECK_CASE == 4
    capi_sqlite_commit(NULL);
#elif CHECK_CASE == 5
    capi_async *advanced_type_must_require_its_header = NULL;
    (void)advanced_type_must_require_its_header;
#elif CHECK_CASE == 6
    capi_include_router(app, "/api", NULL);
#elif CHECK_CASE == 7
    capi_query(ctx, "x", &out);
#elif CHECK_CASE == 8
    capi_form(ctx, "x", &out);
#elif CHECK_CASE == 9
    capi_param_i64(ctx, "id", 1, 10, &number);
#elif CHECK_CASE == 10
    capi_defer(ctx, cleanup, NULL);
#elif CHECK_CASE == 11
    capi_dispatch(app, "GET /", 5, &res);
#elif CHECK_CASE == 12
    capi_server_listen(app, (capi_server_options){0});
#elif CHECK_CASE == 13
    capi_server_run(NULL);
#elif CHECK_CASE == 14
    capi_router_route(NULL, CAPI_GET, "/", handler, NULL);
#elif CHECK_CASE == 15
    capi_query_next(ctx, &cursor, &out, &out);
#elif CHECK_CASE == 16
    capi_template_compile("ok", 2, NULL);
#elif CHECK_CASE == 17
    capi_sqlite_use(ctx, NULL);
#elif CHECK_CASE == 18
    capi_sqlite_copy_blob(ctx, NULL, 0, &out);
#elif CHECK_CASE == 19
    capi_openapi_enable(app, (capi_openapi_options){0});
#elif CHECK_CASE == 20
    capi_route_doc(app, CAPI_GET, "/", handler, NULL, NULL);
#elif CHECK_CASE == 21
    capi_openapi_json(app, NULL);
#elif CHECK_CASE == 22
    capi_json_body(ctx, NULL);
#elif CHECK_CASE == 23
    capi_cors_use(app, "/", (capi_cors_options){0});
#elif CHECK_CASE == 24
    capi_static_mount(app, "/s", "/tmp", (capi_static_options){0});
#elif CHECK_CASE == 25
    capi_cookie(ctx, "sid", &out);
#else
    (void)out; (void)number; (void)cursor; (void)res; (void)cleanup;
    if (capi_route(app, CAPI_GET, "/", handler, NULL)) return;
    if (capi_openapi_enable(app, (capi_openapi_options){0})) return;
    capi_printf(ctx, "%d %s", 42, "checked");
#ifdef CHECK_WORKERS
    capi_work_result result = capi_work_submit(ctx, NULL, work, done, NULL);
    if (result != CAPI_WORK_OK) return;
#endif
#ifdef CHECK_SQLITE
    if (capi_sqlite_commit(NULL) != SQLITE_OK) return;
#endif
#endif
}
