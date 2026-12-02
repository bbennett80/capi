#define _POSIX_C_SOURCE 200809L
#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#endif
#include "capi.h"
#include "capi_openapi.h"
#include "net_support.h"
#include "support.h"
#include <errno.h>
#include <math.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

/* ---- 1. JSON Request Parser & Structured JSON Writer ---- */

static void handle_json_echo(capi_ctx *ctx) {
    const capi_json_val *root = NULL;
    capi_input_result r = capi_json_body(ctx, &root);
    if (r == CAPI_INPUT_NO_MEMORY) return;
    if (r == CAPI_INPUT_CONTENT_TYPE) { capi_text(ctx, 415, "unsupported\n"); return; }
    if (r != CAPI_INPUT_FOUND) { capi_text(ctx, 400, "bad json\n"); return; }

    capi_str name;
    int64_t count = 0;
    uint64_t big = 0;
    double score = 0.0;
    bool active = false;
    CHECK(capi_json_field_str(root, "name", &name) == CAPI_INPUT_FOUND);
    CHECK(capi_json_field_i64(root, "count", INT64_MIN, INT64_MAX, &count) == CAPI_INPUT_FOUND);
    CHECK(capi_json_field_u64(root, "big", 0, UINT64_MAX, &big) == CAPI_INPUT_FOUND);
    CHECK(capi_json_field_f64(root, "score", -100.0, 100.0, &score) == CAPI_INPUT_FOUND);
    CHECK(capi_json_field_bool(root, "active", &active) == CAPI_INPUT_FOUND);
    CHECK(capi_json_field_str(root, "missing", &name) == CAPI_INPUT_MISSING);
    /* Re-read name since missing zeroed it: */
    CHECK(capi_json_field_str(root, "name", &name) == CAPI_INPUT_FOUND);

    const capi_json_val *tags = capi_json_get(root, "tags");
    CHECK(tags && capi_json_type_of(tags) == CAPI_JSON_ARRAY && capi_json_len(tags) == 2);
    capi_str t0, t1;
    CHECK(capi_json_as_str(capi_json_at(tags, 0), &t0) == CAPI_INPUT_FOUND);
    CHECK(capi_json_as_str(capi_json_at(tags, 1), &t1) == CAPI_INPUT_FOUND);
    CHECK(capi_str_eq(t0, "a") && capi_str_eq(t1, "b"));

    /* Iterate object pairs */
    size_t nkeys = capi_json_len(root);
    CHECK(nkeys == 7);
    capi_str k;
    const capi_json_val *v;
    CHECK(capi_json_pair(root, 0, &k, &v) && k.len > 0 && v != NULL);
    CHECK(!capi_json_pair(root, nkeys, &k, &v));

    /* Write structured JSON response using capi_json_writer */
    capi_json_writer w;
    CHECK(capi_json_begin(&w, ctx, 200) == 0);
    CHECK(capi_json_object_begin(&w) == 0);
    CHECK(capi_json_key(&w, "name") == 0 && capi_json_val_str(&w, name) == 0);
    CHECK(capi_json_key(&w, "count") == 0 && capi_json_val_i64(&w, count) == 0);
    CHECK(capi_json_key(&w, "big") == 0 && capi_json_val_u64(&w, big) == 0);
    CHECK(capi_json_key(&w, "score") == 0 && capi_json_val_f64(&w, score) == 0);
    CHECK(capi_json_key(&w, "active") == 0 && capi_json_val_bool(&w, active) == 0);
    CHECK(capi_json_key(&w, "nothing") == 0 && capi_json_val_null(&w) == 0);
    CHECK(capi_json_key(&w, "null_text") == 0 && capi_json_val_text(&w, NULL) == 0);
    CHECK(capi_json_key(&w, "arr") == 0 && capi_json_array_begin(&w) == 0);
    CHECK(capi_json_val_text(&w, "x") == 0 && capi_json_val_i64(&w, 2) == 0);
    CHECK(capi_json_val_raw(&w, CAPI_STR("{\"raw\":true}")) == 0);
    CHECK(capi_json_array_end(&w) == 0);
    CHECK(capi_json_object_end(&w) == 0);
}

static void handle_json_bad_writer(capi_ctx *ctx) {
    capi_json_writer w;
    (void)capi_json_begin(&w, ctx, 200);
    (void)capi_json_object_begin(&w);
    (void)capi_json_key(&w, "nan");
    CHECK(capi_json_val_f64(&w, NAN) == -1);
}

static void handle_json_surrogate(capi_ctx *ctx) {
    const capi_json_val *root = NULL;
    capi_input_result r = capi_json_parse(ctx, capi_body(ctx), &root);
    if (r != CAPI_INPUT_FOUND) { capi_text(ctx, 400, capi_input_name(r)); return; }
    capi_str s;
    CHECK(capi_json_as_str(root, &s) == CAPI_INPUT_FOUND);
    capi_set_header(ctx, "Content-Type", "application/octet-stream");
    capi_write(ctx, s.data, s.len);
}

static void test_json_parser_and_writer(void) {
    capi_app *app = capi_app_new(); CHECK(app);
    CHECK(capi_route(app, CAPI_POST, "/json", handle_json_echo, NULL) == 0);
    CHECK(capi_route(app, CAPI_GET, "/badw", handle_json_bad_writer, NULL) == 0);
    CHECK(capi_route(app, CAPI_POST, "/str", handle_json_surrogate, NULL) == 0);

    const char *body =
        "{\"name\":\"Ada \\\"L\\\"\\n\",\"count\":-9223372036854775808,"
        "\"big\":18446744073709551615,\"score\":-12.5,\"active\":true,"
        "\"tags\":[\"a\",\"b\"],\"nil\":null}";
    char req[1024];
    snprintf(req, sizeof(req),
        "POST /json HTTP/1.1\r\nHost: t\r\nContent-Type: application/problem+json; charset=utf-8\r\n"
        "Content-Length: %zu\r\n\r\n%s", strlen(body), body);
    capi_result r = request_text(app, req, 200);
    body_equals(&r,
        "{\"name\":\"Ada \\\"L\\\"\\u000a\",\"count\":-9223372036854775808,"
        "\"big\":18446744073709551615,\"score\":-12.5,\"active\":true,"
        "\"nothing\":null,\"null_text\":null,\"arr\":[\"x\",2,{\"raw\":true}]}");
    capi_result_free(&r);

    /* Unsupported Content-Type -> 415 */
    r = request_text(app, "POST /json HTTP/1.1\r\nHost: t\r\nContent-Type: text/plain\r\nContent-Length: 2\r\n\r\n{}", 415);
    capi_result_free(&r);

    /* Malformed JSON -> 400 */
    r = request_text(app, "POST /json HTTP/1.1\r\nHost: t\r\nContent-Type: application/json\r\nContent-Length: 5\r\n\r\n{\"a\":", 400);
    capi_result_free(&r);
    r = request_text(app, "POST /json HTTP/1.1\r\nHost: t\r\nContent-Type: application/json\r\nContent-Length: 4\r\n\r\n{}[]", 400);
    capi_result_free(&r);

    /* UTF-16 surrogate pair \uD83D\uDE00 -> UTF-8 F0 9F 98 80, plus \u0000 preserved */
    const char *sur = "\"\\uD83D\\uDE00\\u0000!\"";
    snprintf(req, sizeof(req), "POST /str HTTP/1.1\r\nHost: t\r\nContent-Length: %zu\r\n\r\n%s", strlen(sur), sur);
    r = request_text(app, req, 200);
    capi_str b = response_body_view(&r);
    CHECK(b.len == 6 && (unsigned char)b.data[0] == 0xF0 && (unsigned char)b.data[1] == 0x9F &&
          (unsigned char)b.data[2] == 0x98 && (unsigned char)b.data[3] == 0x80 &&
          b.data[4] == '\0' && b.data[5] == '!');
    capi_result_free(&r);

    /* Lone surrogate rejected */
    const char *lone = "\"\\uD800\"";
    snprintf(req, sizeof(req), "POST /str HTTP/1.1\r\nHost: t\r\nContent-Length: %zu\r\n\r\n%s", strlen(lone), lone);
    r = request_text(app, req, 400);
    body_equals(&r, "encoding");
    capi_result_free(&r);

    /* Deep nesting > 64 rejected */
    char deep[200];
    memset(deep, '[', 70); memset(deep + 70, ']', 70); deep[140] = 0;
    snprintf(req, sizeof(req), "POST /str HTTP/1.1\r\nHost: t\r\nContent-Length: 140\r\n\r\n%s", deep);
    r = request_text(app, req, 400); capi_result_free(&r);

    /* Writer NaN failure -> clean 500 */
    r = request_text(app, "GET /badw HTTP/1.1\r\nHost: t\r\n\r\n", 500);
    capi_result_free(&r);
    capi_app_free(app);
}

/* ---- 2. Cookies, Accessors & Typed Inputs ---- */

static void mw_inspect_resp_header(capi_ctx *ctx) {
    capi_next(ctx);
    capi_str ct = capi_response_header(ctx, "content-type");
    if (ct.len) capi_set_header(ctx, "X-Saw-CT", "yes");
}

static void handle_inputs(capi_ctx *ctx) {
    CHECK(capi_str_eq(capi_target(ctx), "/in/a%20b+c?u=18446744073709551615&f=-3.25e1&b=true"));
    CHECK(capi_str_eq(capi_query_raw(ctx), "u=18446744073709551615&f=-3.25e1&b=true"));
    CHECK(capi_remote_addr(ctx).len == 0); /* empty in capi_dispatch */

    /* capi_param_decoded keeps '+' literal per RFC 3986 */
    capi_str dec;
    CHECK(capi_param_decoded(ctx, "seg", &dec) == CAPI_INPUT_FOUND);
    CHECK(capi_str_eq(dec, "a b+c"));

    /* Iterate all request headers including duplicates */
    capi_cursor hc = {0};
    capi_str hn, hv;
    int xdup = 0;
    while (capi_header_next(ctx, &hc, &hn, &hv) == CAPI_INPUT_FOUND) {
        if (capi_str_caseeq(hn, "X-Dup")) ++xdup;
    }
    CHECK(xdup == 2);

    /* u64, f64, bool query helpers */
    uint64_t u = 0;
    double f = 0.0;
    bool b = false;
    CHECK(capi_query_u64(ctx, "u", 0, UINT64_MAX, &u) == CAPI_INPUT_FOUND && u == UINT64_MAX);
    CHECK(capi_query_f64(ctx, "f", -100.0, 100.0, &f) == CAPI_INPUT_FOUND && fabs(f - (-32.5)) < 1e-9);
    CHECK(capi_query_bool(ctx, "b", &b) == CAPI_INPUT_FOUND && b == true);

    /* Strict rejection checks */
    CHECK(capi_str_u64(CAPI_STR("-1"), 0, 10, &u) == CAPI_INPUT_VALUE);
    CHECK(capi_str_u64(CAPI_STR("18446744073709551616"), 0, UINT64_MAX, &u) == CAPI_INPUT_RANGE);
    CHECK(capi_str_f64(CAPI_STR("NaN"), -10, 10, &f) == CAPI_INPUT_VALUE);
    CHECK(capi_str_f64(CAPI_STR("inf"), -10, 10, &f) == CAPI_INPUT_VALUE);
    CHECK(capi_str_f64(CAPI_STR("0x1p2"), -10, 10, &f) == CAPI_INPUT_VALUE);
    CHECK(capi_str_f64(CAPI_STR("1."), -10, 10, &f) == CAPI_INPUT_VALUE);
    CHECK(capi_str_f64(CAPI_STR(" 1.5"), -10, 10, &f) == CAPI_INPUT_VALUE);
    CHECK(capi_str_f64(CAPI_STR("50.0"), 0.0, 10.0, &f) == CAPI_INPUT_RANGE);
    CHECK(capi_str_bool(CAPI_STR("false"), &b) == CAPI_INPUT_FOUND && b == false);
    CHECK(capi_str_bool(CAPI_STR("0"), &b) == CAPI_INPUT_FOUND && b == false);
    CHECK(capi_str_bool(CAPI_STR("1"), &b) == CAPI_INPUT_FOUND && b == true);
    CHECK(capi_str_bool(CAPI_STR("yes"), &b) == CAPI_INPUT_VALUE);

    /* Cookie parsing across multiple Cookie headers */
    capi_str cv;
    CHECK(capi_cookie(ctx, "sid", &cv) == CAPI_INPUT_FOUND && capi_str_eq(cv, "abc123"));
    CHECK(capi_cookie(ctx, "theme", &cv) == CAPI_INPUT_FOUND && capi_str_eq(cv, "dark"));
    CHECK(capi_cookie(ctx, "second", &cv) == CAPI_INPUT_FOUND && capi_str_eq(cv, "ok"));
    CHECK(capi_cookie(ctx, "absent", &cv) == CAPI_INPUT_MISSING);

    /* Set-Cookie builder */
    CHECK(capi_set_cookie(ctx, "sid", "xyz789", (capi_cookie_options){
        .path = "/", .domain = "example.com", .max_age = 3600, .has_max_age = true,
        .secure = true, .http_only = true, .same_site = CAPI_SAMESITE_LAX,
    }) == 0);
    CHECK(capi_set_cookie(ctx, "prefs", "compact", (capi_cookie_options){
        .path = "/", .same_site = CAPI_SAMESITE_STRICT,
    }) == 0);
    capi_text(ctx, 200, "ok");
}

static void handle_bad_cookie(capi_ctx *ctx) {
    CHECK(capi_set_cookie(ctx, "sid", "bad;value", (capi_cookie_options){0}) == -1);
}

static void test_inputs_and_cookies(void) {
    capi_app *app = capi_app_new(); CHECK(app);
    CHECK(capi_use(app, "/", mw_inspect_resp_header, NULL) == 0);
    CHECK(capi_route(app, CAPI_GET, "/in/:seg", handle_inputs, NULL) == 0);
    CHECK(capi_route(app, CAPI_GET, "/badc", handle_bad_cookie, NULL) == 0);

    capi_result r = request_text(app,
        "GET /in/a%20b+c?u=18446744073709551615&f=-3.25e1&b=true HTTP/1.1\r\n"
        "Host: t\r\n"
        "X-Dup: one\r\n"
        "X-Dup: two\r\n"
        "Cookie: sid=abc123; broken; theme=\"dark\"\r\n"
        "Cookie: second=ok\r\n\r\n", 200);
    CHECK(response_contains(&r, "X-Saw-CT: yes\r\n"));
    CHECK(response_contains(&r, "Set-Cookie: sid=xyz789; Path=/; Domain=example.com; Max-Age=3600; Secure; HttpOnly; SameSite=Lax\r\n"));
    CHECK(response_contains(&r, "Set-Cookie: prefs=compact; Path=/; SameSite=Strict\r\n"));
    capi_result_free(&r);

    r = request_text(app, "GET /badc HTTP/1.1\r\nHost: t\r\n\r\n", 500);
    capi_result_free(&r);
    capi_app_free(app);
}

/* ---- 3. Built-In CORS Middleware ---- */

static void handle_ping(capi_ctx *ctx) { capi_json(ctx, 200, "{\"ok\":true}"); }

static void test_cors(void) {
    capi_app *app = capi_app_new(); CHECK(app);
    const char *wild[] = {"*"};
    /* Wildcard + allow_credentials MUST be rejected. */
    CHECK(capi_cors_use(app, "/api", (capi_cors_options){
        .origins = wild, .norigins = 1, .allow_credentials = true,
    }) == -1);

    const char *origins[] = {"https://app.example.com", "http://localhost:3000"};
    const char *expose[] = {"X-Request-Id"};
    CHECK(capi_cors_use(app, "/api", (capi_cors_options){
        .origins = origins, .norigins = 2,
        .expose_headers = expose, .nexpose_headers = 1,
        .max_age = 600, .allow_credentials = true,
    }) == 0);
    CHECK(capi_route(app, CAPI_GET, "/api/ping", handle_ping, NULL) == 0);

    /* Allowed preflight */
    capi_result r = request_text(app,
        "OPTIONS /api/ping HTTP/1.1\r\nHost: t\r\n"
        "Origin: https://app.example.com\r\n"
        "Access-Control-Request-Method: POST\r\n\r\n", 204);
    CHECK(response_contains(&r, "Access-Control-Allow-Origin: https://app.example.com\r\n"));
    CHECK(response_contains(&r, "Access-Control-Allow-Credentials: true\r\n"));
    CHECK(response_contains(&r, "Access-Control-Allow-Methods: GET, POST, PUT, PATCH, DELETE, OPTIONS\r\n"));
    CHECK(response_contains(&r, "Access-Control-Max-Age: 600\r\n"));
    CHECK(response_contains(&r, "Vary: Origin\r\n"));
    capi_result_free(&r);

    /* Allowed actual GET */
    r = request_text(app,
        "GET /api/ping HTTP/1.1\r\nHost: t\r\nOrigin: http://localhost:3000\r\n\r\n", 200);
    CHECK(response_contains(&r, "Access-Control-Allow-Origin: http://localhost:3000\r\n"));
    CHECK(response_contains(&r, "Access-Control-Expose-Headers: X-Request-Id\r\n"));
    capi_result_free(&r);

    /* Disallowed origin preflight -> 403 without ACAO */
    r = request_text(app,
        "OPTIONS /api/ping HTTP/1.1\r\nHost: t\r\n"
        "Origin: https://evil.example\r\n"
        "Access-Control-Request-Method: DELETE\r\n\r\n", 403);
    CHECK(!response_contains(&r, "Access-Control-Allow-Origin:"));
    capi_result_free(&r);

    /* Disallowed origin actual GET -> passes through without ACAO */
    r = request_text(app,
        "GET /api/ping HTTP/1.1\r\nHost: t\r\nOrigin: https://evil.example\r\n\r\n", 200);
    CHECK(!response_contains(&r, "Access-Control-Allow-Origin:"));
    capi_result_free(&r);
    capi_app_free(app);
}

/* ---- 4. Hardened Static File & Directory Serving ---- */

static void write_all(const char *path, const char *content) {
    FILE *f = fopen(path, "wb");
    CHECK(f != NULL);
    CHECK(fwrite(content, 1, strlen(content), f) == strlen(content));
    CHECK(fclose(f) == 0);
}

static void handle_direct_file(capi_ctx *ctx) {
    (void)capi_send_file(ctx, capi_data(ctx));
}

static void test_static_files(void) {
    char dir_tpl[] = "/tmp/capi_static_XXXXXX";
    char *root = mkdtemp(dir_tpl);
    CHECK(root != NULL);

    char outside[256], idx[256], sub[256], js[256], secret[256], linkpath[256];
    snprintf(outside, sizeof(outside), "%s_outside.txt", root);
    snprintf(idx, sizeof(idx), "%s/index.html", root);
    snprintf(sub, sizeof(sub), "%s/sub", root);
    snprintf(js, sizeof(js), "%s/sub/app.js", root);
    snprintf(secret, sizeof(secret), "%s/.secret", root);
    snprintf(linkpath, sizeof(linkpath), "%s/escape.txt", root);

    write_all(outside, "TOP_SECRET");
    write_all(idx, "<h1>Hello Static</h1>");
    CHECK(mkdir(sub, 0755) == 0);
    write_all(js, "0123456789abcdef");
    write_all(secret, "hidden");
    CHECK(symlink(outside, linkpath) == 0);

    capi_app *app = capi_app_new(); CHECK(app);
    CHECK(capi_static_mount(app, "/assets", root, (capi_static_options){
        .index_file = "index.html",
        .cache_control = "public, max-age=60",
    }) == 0);
    CHECK(capi_route(app, CAPI_GET, "/direct", handle_direct_file, js) == 0);
    CHECK(capi_openapi_enable(app, (capi_openapi_options){.title = "Static"}) == 0);

    /* Index file at /assets and /assets/ */
    capi_result r = request_text(app, "GET /assets HTTP/1.1\r\nHost: t\r\n\r\n", 200);
    CHECK(response_contains(&r, "Content-Type: text/html; charset=utf-8\r\n"));
    CHECK(response_contains(&r, "Cache-Control: public, max-age=60\r\n"));
    CHECK(response_contains(&r, "Accept-Ranges: bytes\r\n"));
    body_equals(&r, "<h1>Hello Static</h1>");
    capi_result_free(&r);

    /* Nested JS file + extract ETag for 304 check */
    r = request_text(app, "GET /assets/sub/app.js HTTP/1.1\r\nHost: t\r\n\r\n", 200);
    CHECK(response_contains(&r, "Content-Type: application/javascript; charset=utf-8\r\n"));
    body_equals(&r, "0123456789abcdef");
    const char *ep = strstr(r.data, "ETag: ");
    CHECK(ep != NULL);
    ep += 6;
    const char *ee = strstr(ep, "\r\n");
    CHECK(ee != NULL);
    char etag[64];
    size_t elen = (size_t)(ee - ep);
    CHECK(elen < sizeof(etag));
    memcpy(etag, ep, elen); etag[elen] = '\0';
    capi_result_free(&r);

    /* If-None-Match -> 304 */
    char cond[256];
    snprintf(cond, sizeof(cond), "GET /assets/sub/app.js HTTP/1.1\r\nHost: t\r\nIf-None-Match: %s\r\n\r\n", etag);
    r = request_text(app, cond, 304);
    body_equals(&r, "");
    capi_result_free(&r);

    /* Range -> 206 Partial Content */
    r = request_text(app, "GET /assets/sub/app.js HTTP/1.1\r\nHost: t\r\nRange: bytes=2-5\r\n\r\n", 206);
    CHECK(response_contains(&r, "Content-Range: bytes 2-5/16\r\n"));
    body_equals(&r, "2345");
    capi_result_free(&r);

    /* Suffix range -> 206 */
    r = request_text(app, "GET /assets/sub/app.js HTTP/1.1\r\nHost: t\r\nRange: bytes=-4\r\n\r\n", 206);
    CHECK(response_contains(&r, "Content-Range: bytes 12-15/16\r\n"));
    body_equals(&r, "cdef");
    capi_result_free(&r);

    /* Unsatisfiable range -> 416 */
    r = request_text(app, "GET /assets/sub/app.js HTTP/1.1\r\nHost: t\r\nRange: bytes=100-200\r\n\r\n", 416);
    CHECK(response_contains(&r, "Content-Range: bytes */16\r\n"));
    capi_result_free(&r);

    /* Traversal, dotfiles, symlinks, NUL, backslash all blocked (404) */
    r = request_text(app, "GET /assets/../etc/passwd HTTP/1.1\r\nHost: t\r\n\r\n", 404); capi_result_free(&r);
    r = request_text(app, "GET /assets/%2e%2e/etc/passwd HTTP/1.1\r\nHost: t\r\n\r\n", 404); capi_result_free(&r);
    r = request_text(app, "GET /assets/.secret HTTP/1.1\r\nHost: t\r\n\r\n", 404); capi_result_free(&r);
    r = request_text(app, "GET /assets/escape.txt HTTP/1.1\r\nHost: t\r\n\r\n", 404); capi_result_free(&r);
    r = request_text(app, "GET /assets/sub%5capp.js HTTP/1.1\r\nHost: t\r\n\r\n", 404); capi_result_free(&r);
    r = request_text(app, "GET /assets/sub/app.js%00.txt HTTP/1.1\r\nHost: t\r\n\r\n", 404); capi_result_free(&r);

    /* Direct capi_send_file */
    r = request_text(app, "GET /direct HTTP/1.1\r\nHost: t\r\n\r\n", 200);
    body_equals(&r, "0123456789abcdef");
    capi_result_free(&r);

    /* Static mount routes excluded from OpenAPI schema */
    r = request_text(app, "GET /openapi.json HTTP/1.1\r\nHost: t\r\n\r\n", 200);
    CHECK(!body_contains(&r, "/assets"));
    capi_result_free(&r);

    capi_app_free(app);
    unlink(linkpath); unlink(secret); unlink(js); rmdir(sub); unlink(idx); rmdir(root); unlink(outside);
}

/* ---- 5. Remote Addr & Server Stats (Live Loopback Socket) ---- */

static char observed_remote[48];
static capi_server *live_server;

static void stop_live(int sig) { (void)sig; capi_server_stop(live_server); }

static void handle_whoami(capi_ctx *ctx) {
    capi_str ip = capi_remote_addr(ctx);
    capi_json(ctx, 200, "{\"ip\":");
    capi_json_string(ctx, ip);
    capi_write(ctx, "}", 1);
}

static void handle_stats(capi_ctx *ctx) {
    capi_server_stats st = {0};
    capi_server_get_stats(live_server, &st);
    capi_json_writer w;
    CHECK(capi_json_begin(&w, ctx, 200) == 0);
    CHECK(capi_json_object_begin(&w) == 0);
    CHECK(capi_json_key(&w, "max") == 0 && capi_json_val_u64(&w, st.max_connections) == 0);
    CHECK(capi_json_key(&w, "active") == 0 && capi_json_val_u64(&w, st.active_connections) == 0);
    CHECK(capi_json_key(&w, "accepted") == 0 && capi_json_val_u64(&w, st.accepted_total) == 0);
    CHECK(capi_json_key(&w, "rejected") == 0 && capi_json_val_u64(&w, st.rejected_capacity_total) == 0);
    CHECK(capi_json_object_end(&w) == 0);
}

static void record_remote_finish(const capi_request_report *r, void *data) {
    (void)data;
    if (r->remote_addr.len && r->remote_addr.len < sizeof(observed_remote)) {
        memcpy(observed_remote, r->remote_addr.data, r->remote_addr.len);
        observed_remote[r->remote_addr.len] = '\0';
    }
}

static size_t read_until_char(int fd, char *buf, size_t cap, char stop_ch) {
    size_t len = 0;
    while (len + 1 < cap) {
        ssize_t n = recv(fd, buf + len, cap - 1 - len, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        len += (size_t)n;
        buf[len] = '\0';
        if (strchr(buf, stop_ch)) break;
    }
    buf[len] = '\0';
    return len;
}

static void test_remote_addr_and_stats(void) {
    int ready_pipe[2];
    CHECK(pipe(ready_pipe) == 0);

    pid_t pid = fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        close(ready_pipe[0]);
        capi_app *app = capi_app_new(); CHECK(app);
        capi_on_finish(app, record_remote_finish, NULL);
        CHECK(capi_route(app, CAPI_GET, "/whoami", handle_whoami, NULL) == 0);
        CHECK(capi_route(app, CAPI_GET, "/stats", handle_stats, NULL) == 0);
        capi_server *srv = capi_server_listen(app, (capi_server_options){
            .host = "127.0.0.1", .port = 0, .max_connections = 1,
        });
        CHECK(srv != NULL);
        uint16_t bound = capi_server_port(srv);
        live_server = srv;
        struct sigaction sa = {0};
        sa.sa_handler = stop_live;
        sigemptyset(&sa.sa_mask);
        sigaction(SIGTERM, &sa, NULL);
        CHECK(write(ready_pipe[1], &bound, sizeof(bound)) == (ssize_t)sizeof(bound));
        close(ready_pipe[1]);
        int rc = capi_server_run(srv);
        bool ok = (rc == 0) && (strcmp(observed_remote, "127.0.0.1") == 0);
        capi_server_free(srv);
        capi_app_free(app);
        _exit(ok ? 0 : 1);
    }

    close(ready_pipe[1]);
    uint16_t port = 0;
    CHECK(read(ready_pipe[0], &port, sizeof(port)) == (ssize_t)sizeof(port));
    close(ready_pipe[0]);
    CHECK(port > 0);

    int fd1 = net_connect_v4(port, 5); CHECK(fd1 >= 0);
    CHECK(net_send_all(fd1, "GET /whoami HTTP/1.1\r\nHost: localhost\r\n\r\n", 41) == 0);
    char buf[512];
    size_t n = read_until_char(fd1, buf, sizeof(buf), '}');
    CHECK(n > 0 && strstr(buf, "\"ip\":\"127.0.0.1\"") != NULL);

    /* While fd1 occupies the single slot, a second socket is rejected at capacity! */
    int fd2 = net_connect_v4(port, 5); CHECK(fd2 >= 0);
    char tmp[16];
    (void)recv(fd2, tmp, sizeof(tmp), 0);
    close(fd2);

    CHECK(net_send_all(fd1, "GET /stats HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n", 59) == 0);
    n = read_until_char(fd1, buf, sizeof(buf), '}');
    CHECK(n > 0);
    CHECK(strstr(buf, "\"max\":1") != NULL);
    CHECK(strstr(buf, "\"active\":1") != NULL);
    CHECK(strstr(buf, "\"accepted\":1") != NULL);
    CHECK(strstr(buf, "\"rejected\":1") != NULL);
    close(fd1);

    kill(pid, SIGTERM);
    int wstatus = 0;
    CHECK(waitpid(pid, &wstatus, 0) == pid && WIFEXITED(wstatus) && WEXITSTATUS(wstatus) == 0);
}

int main(void) {
    test_json_parser_and_writer();
    test_inputs_and_cookies();
    test_cors();
    test_static_files();
    test_remote_addr_and_stats();
    printf("ergonomics: %u checks passed\n", checks);
    return 0;
}
