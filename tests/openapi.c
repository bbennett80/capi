#include "capi_openapi.h"
#include "support.h"
#include <string.h>

static void noop(capi_ctx *ctx) { capi_text(ctx, 200, "ok\n"); }

static void test_auto_discovery(void) {
    capi_app *app = capi_app_new(); CHECK(app);
    CHECK(capi_route(app, CAPI_GET, "/", noop, NULL) == 0);
    CHECK(capi_route(app, CAPI_GET, "/users/:id", noop, NULL) == 0);
    CHECK(capi_route(app, CAPI_DELETE, "/users/:user_id", noop, NULL) == 0);
    CHECK(capi_route(app, CAPI_GET, "/users/", noop, NULL) == 0);
    CHECK(capi_route(app, CAPI_GET, "/files/*rest", noop, NULL) == 0);
    CHECK(capi_route(app, CAPI_ANY, "/echo", noop, NULL) == 0);
    CHECK(capi_openapi_enable(app, (capi_openapi_options){
        .title = "Auto API",
        .version = "2.0.0",
    }) == 0);
    /* Routes registered AFTER capi_openapi_enable are also discovered. */
    CHECK(capi_route(app, CAPI_POST, "/late/:slug", noop, NULL) == 0);

    capi_result r = request_text(app, "GET /openapi.json HTTP/1.1\r\nHost: test\r\n\r\n", 200);
    CHECK(response_contains(&r, "Content-Type: application/json; charset=utf-8\r\n"));
    CHECK(response_contains(&r, "Cache-Control: no-store\r\n"));
    CHECK(body_contains(&r, "\"openapi\":\"3.1.0\""));
    CHECK(body_contains(&r, "\"title\":\"Auto API\",\"version\":\"2.0.0\""));
    CHECK(body_contains(&r, "\"/\":{\"get\":"));
    CHECK(body_contains(&r, "\"/users/{id}\":{\"get\":"));
    CHECK(body_contains(&r, "\"/users/{user_id}\":{\"delete\":"));
    CHECK(body_contains(&r, "\"/users/\":{\"get\":"));
    CHECK(body_contains(&r, "\"/files/{rest}\":{\"get\":"));
    CHECK(body_contains(&r, "\"/late/{slug}\":{\"post\":"));
    /* Auto-discovered path parameters are required string schemas. */
    CHECK(body_contains(&r, "{\"name\":\"id\",\"in\":\"path\",\"required\":true,\"schema\":{\"type\":\"string\"}}"));
    CHECK(body_contains(&r, "{\"name\":\"rest\",\"in\":\"path\",\"required\":true,\"schema\":{\"type\":\"string\"}}"));
    /* CAPI_ANY expands to standard HTTP methods. */
    CHECK(body_contains(&r, "\"/echo\":{\"get\":") && body_contains(&r, "\"post\":") && body_contains(&r, "\"delete\":"));
    /* /docs and /openapi.json are excluded from the generated schema. */
    CHECK(!body_contains(&r, "\"/docs\""));
    CHECK(!body_contains(&r, "\"/openapi.json\""));
    capi_result_free(&r);

    r = request_text(app, "GET /docs HTTP/1.1\r\nHost: test\r\n\r\n", 200);
    CHECK(response_contains(&r, "Content-Type: text/html; charset=utf-8\r\n"));
    CHECK(body_contains(&r, "<title>Auto API - Swagger UI</title>"));
    CHECK(body_contains(&r, "swagger-ui-dist@5/swagger-ui-bundle.js"));
    CHECK(body_contains(&r, "swagger-ui-dist@5/swagger-ui.css"));
    CHECK(body_contains(&r, "url: \"\\/openapi.json\""));
    CHECK(body_contains(&r, "SwaggerUIBundle"));
    capi_result_free(&r);

    /* Direct export helper matches HTTP output and is NUL-terminated. */
    size_t len = 0;
    char *json = capi_openapi_json(app, &len);
    CHECK(json && len > 0 && strlen(json) == len);
    CHECK(strstr(json, "\"title\":\"Auto API\"") != NULL);
    free(json);
    capi_app_free(app);
}

static void register_from_stack(capi_app *app) {
    char tag_buf[16] = "items";
    char sum_buf[32] = "Create an item";
    char desc_buf[32] = "Creates a record";
    const char *tags[] = {tag_buf};
    capi_openapi_param params[] = {
        {.name = "org", .in = CAPI_PARAM_PATH, .type = CAPI_SCHEMA_STRING, .description = "Org slug", .min_length = 2, .max_length = 32},
        {.name = "dry_run", .in = CAPI_PARAM_QUERY, .type = CAPI_SCHEMA_BOOLEAN, .description = "Validate only"},
        {.name = "X-Trace", .in = CAPI_PARAM_HEADER, .type = CAPI_SCHEMA_STRING, .required = true},
        {.name = "session", .in = CAPI_PARAM_COOKIE, .type = CAPI_SCHEMA_STRING},
    };
    capi_openapi_field body_fields[] = {
        {.name = "title", .type = CAPI_SCHEMA_STRING, .required = true, .min_length = 1, .max_length = 100, .example = "Book"},
        {.name = "pages", .type = CAPI_SCHEMA_INTEGER, .format = "int64", .required = false},
    };
    capi_openapi_body body = {
        .description = "Item payload",
        .content_type = "application/x-www-form-urlencoded",
        .fields = body_fields,
        .nfields = CAPI_OPENAPI_COUNT(body_fields),
        .example_json = "{\"title\":\"Book\"}",
        .required = true,
    };
    capi_openapi_response resps[] = {
        {.status = 201, .description = "Created item", .fields = body_fields, .nfields = CAPI_OPENAPI_COUNT(body_fields)},
        {.status = 204}, /* bodyless, default reason "No Content" */
        {.status = 422, .schema_json = "{\"type\":\"object\",\"properties\":{\"error\":{\"type\":\"string\"}}}"},
    };
    capi_openapi_op op = {
        .summary = sum_buf,
        .description = desc_buf,
        .operation_id = "create_org_item",
        .tags = tags,
        .ntags = 1,
        .params = params,
        .nparams = CAPI_OPENAPI_COUNT(params),
        .request_body = &body,
        .responses = resps,
        .nresponses = CAPI_OPENAPI_COUNT(resps),
        .security_scheme = "bearerAuth",
        .deprecated = true,
    };
    CHECK(capi_route_doc(app, CAPI_POST, "/orgs/:org/items", noop, NULL, &op) == 0);
    /* Clobber stack buffers to prove deep copy. */
    memset(tag_buf, 'X', sizeof(tag_buf) - 1);
    memset(sum_buf, 'Y', sizeof(sum_buf) - 1);
    memset(desc_buf, 'Z', sizeof(desc_buf) - 1);
}

static void test_rich_metadata_and_routers(void) {
    capi_app *app = capi_app_new(); CHECK(app);
    register_from_stack(app);

    /* Hidden route excluded from OpenAPI. */
    capi_openapi_op hidden = {.exclude = true};
    CHECK(capi_route_doc(app, CAPI_GET, "/internal", noop, NULL, &hidden) == 0);

    /* Nested routers with tags, deduplication, and security scheme inheritance. */
    capi_router *child = capi_router_new(); CHECK(child);
    CHECK(capi_router_tag(child, "users") == 0);
    CHECK(capi_router_tag(child, "users") == 0); /* duplicate ignored */
    CHECK(capi_router_security(child, "apiKeyAuth") == 0);
    const char *rt_tags[] = {"users", "read"};
    capi_openapi_param id_p[] = {
        {.name = "id", .in = CAPI_PARAM_PATH, .type = CAPI_SCHEMA_INTEGER, .has_minimum = true, .minimum = 1, .has_maximum = true, .maximum = 9999},
    };
    capi_openapi_op show_op = {.summary = "Show user", .tags = rt_tags, .ntags = 2, .params = id_p, .nparams = 1};
    CHECK(capi_router_route_doc(child, CAPI_GET, "/:id", noop, NULL, &show_op) == 0);
    CHECK(capi_router_route(child, CAPI_GET, "", noop, NULL) == 0);

    capi_router *parent = capi_router_new(); CHECK(parent);
    CHECK(capi_router_tag(parent, "v1") == 0);
    CHECK(capi_router_include(parent, "/users", child) == 0);
    capi_router_free(child);
    CHECK(capi_include_router(app, "/api/v1", parent) == 0);
    capi_router_free(parent);

    const capi_openapi_server servers[] = {{.url = "https://api.example.com", .description = "Prod"}};
    const capi_openapi_tag app_tags[] = {{.name = "users", .description = "User operations"}};
    const capi_openapi_security sec[] = {
        {.name = "bearerAuth", .kind = CAPI_SECURITY_HTTP_BEARER, .bearer_format = "JWT", .description = "JWT bearer"},
        {.name = "basicAuth", .kind = CAPI_SECURITY_HTTP_BASIC},
        {.name = "apiKeyAuth", .kind = CAPI_SECURITY_API_KEY_HEADER, .param_name = "X-API-Key"},
        {.name = "queryKey", .kind = CAPI_SECURITY_API_KEY_QUERY, .param_name = "api_key"},
        {.name = "cookieKey", .kind = CAPI_SECURITY_API_KEY_COOKIE, .param_name = "sid"},
    };
    CHECK(capi_openapi_enable(app, (capi_openapi_options){
        .title = "Rich API",
        .version = "1.2.3",
        .description = "Markdown **docs**",
        .terms_of_service = "https://example.com/terms",
        .contact_name = "Team",
        .contact_url = "https://example.com",
        .contact_email = "team@example.com",
        .license_name = "MIT",
        .license_url = "https://opensource.org/licenses/MIT",
        .servers = servers, .nservers = 1,
        .tags = app_tags, .ntags = 1,
        .security = sec, .nsecurity = CAPI_OPENAPI_COUNT(sec),
    }) == 0);

    char *json = capi_openapi_json(app, NULL); CHECK(json);
    CHECK(strstr(json, "\"summary\":\"Create an item\""));
    CHECK(strstr(json, "\"description\":\"Creates a record\""));
    CHECK(strstr(json, "\"operationId\":\"create_org_item\""));
    CHECK(strstr(json, "\"deprecated\":true"));
    CHECK(strstr(json, "\"security\":[{\"bearerAuth\":[]}]"));
    CHECK(strstr(json, "\"minLength\":2,\"maxLength\":32"));
    CHECK(strstr(json, "\"in\":\"query\""));
    CHECK(strstr(json, "\"in\":\"header\""));
    CHECK(strstr(json, "\"in\":\"cookie\""));
    CHECK(strstr(json, "\"application/x-www-form-urlencoded\""));
    CHECK(strstr(json, "\"required\":[\"title\"]"));
    CHECK(strstr(json, "\"204\":{\"description\":\"No Content\"}"));
    CHECK(strstr(json, "\"422\":{\"description\":\"Unprocessable Content\",\"content\":{\"application/json\":{\"schema\":{\"type\":\"object\""));
    /* Router tag merging & deduplication: outer v1, then users, then read */
    CHECK(strstr(json, "\"/api/v1/users/{id}\":{\"get\":{\"tags\":[\"v1\",\"users\",\"read\"]"));
    CHECK(strstr(json, "\"minimum\":1,\"maximum\":9999"));
    CHECK(strstr(json, "\"security\":[{\"apiKeyAuth\":[]}]"));
    /* Plain route inside tagged/secured router still inherits tags and security. */
    CHECK(strstr(json, "\"/api/v1/users\":{\"get\":{\"tags\":[\"v1\",\"users\"],\"security\":[{\"apiKeyAuth\":[]}]"));
    /* Hidden route absent. */
    CHECK(!strstr(json, "/internal"));
    /* Info, servers, tags, components.securitySchemes present. */
    CHECK(strstr(json, "\"termsOfService\":\"https://example.com/terms\""));
    CHECK(strstr(json, "\"contact\":{\"name\":\"Team\",\"url\":\"https://example.com\",\"email\":\"team@example.com\"}"));
    CHECK(strstr(json, "\"license\":{\"name\":\"MIT\",\"url\":\"https://opensource.org/licenses/MIT\"}"));
    CHECK(strstr(json, "\"servers\":[{\"url\":\"https://api.example.com\",\"description\":\"Prod\"}]"));
    CHECK(strstr(json, "\"bearerFormat\":\"JWT\""));
    CHECK(strstr(json, "\"type\":\"apiKey\",\"in\":\"header\",\"name\":\"X-API-Key\""));
    CHECK(strstr(json, "\"type\":\"apiKey\",\"in\":\"query\",\"name\":\"api_key\""));
    CHECK(strstr(json, "\"type\":\"apiKey\",\"in\":\"cookie\",\"name\":\"sid\""));
    free(json);
    capi_app_free(app);
}

static void test_custom_urls_security_and_escaping(void) {
    capi_app *app = capi_app_new(); CHECK(app);
    CHECK(capi_route(app, CAPI_GET, "/ping", noop, NULL) == 0);
    CHECK(capi_openapi_enable(app, (capi_openapi_options){
        .title = "Evil </script><img src=x onerror=alert(1)> & \"API\"",
        .openapi_url = "/spec/v1.json",
        .docs_url = "/swagger",
        .swagger_js_url = "/assets/swagger-ui-bundle.js",
        .swagger_css_url = "/assets/swagger-ui.css",
        .swagger_favicon_url = "/assets/favicon.ico",
        .disable_try_it_out = true,
    }) == 0);

    capi_result r = request_text(app, "GET /swagger HTTP/1.1\r\nHost: test\r\n\r\n", 200);
    CHECK(!body_contains(&r, "</script><img"));
    CHECK(body_contains(&r, "&lt;/script&gt;&lt;img"));
    CHECK(body_contains(&r, "&amp; &quot;API&quot;"));
    CHECK(body_contains(&r, "href=\"/assets/swagger-ui.css\""));
    CHECK(body_contains(&r, "src=\"/assets/swagger-ui-bundle.js\""));
    CHECK(body_contains(&r, "href=\"/assets/favicon.ico\""));
    CHECK(body_contains(&r, "supportedSubmitMethods: []"));
    CHECK(body_contains(&r, "url: \"\\/spec\\/v1.json\""));
    capi_result_free(&r);

    r = request_text(app, "GET /spec/v1.json HTTP/1.1\r\nHost: test\r\n\r\n", 200);
    CHECK(body_contains(&r, "\"/ping\""));
    capi_result_free(&r);

    /* Old default URLs are 404. */
    r = request_text(app, "GET /docs HTTP/1.1\r\nHost: test\r\n\r\n", 404); capi_result_free(&r);
    r = request_text(app, "GET /openapi.json HTTP/1.1\r\nHost: test\r\n\r\n", 404); capi_result_free(&r);
    capi_app_free(app);

    /* Disable docs_url while keeping openapi_url. */
    app = capi_app_new(); CHECK(app);
    CHECK(capi_openapi_enable(app, (capi_openapi_options){.docs_url = ""}) == 0);
    r = request_text(app, "GET /openapi.json HTTP/1.1\r\nHost: test\r\n\r\n", 200); capi_result_free(&r);
    r = request_text(app, "GET /docs HTTP/1.1\r\nHost: test\r\n\r\n", 404); capi_result_free(&r);
    capi_app_free(app);

    /* Disable both URLs: metadata still works for offline capi_openapi_json. */
    app = capi_app_new(); CHECK(app);
    CHECK(capi_route(app, CAPI_GET, "/a", noop, NULL) == 0);
    CHECK(capi_openapi_enable(app, (capi_openapi_options){.title = "Offline", .openapi_url = "", .docs_url = ""}) == 0);
    r = request_text(app, "GET /openapi.json HTTP/1.1\r\nHost: test\r\n\r\n", 404); capi_result_free(&r);
    char *json = capi_openapi_json(app, NULL); CHECK(json && strstr(json, "\"Offline\"") && strstr(json, "\"/a\""));
    free(json);
    capi_app_free(app);
}

static void test_validation_conflicts_and_freeze(void) {
    capi_app *app = capi_app_new(); CHECK(app);
    /* Invalid Swagger asset URLs rejected. */
    CHECK(capi_openapi_enable(app, (capi_openapi_options){.swagger_js_url = "javascript:alert(1)"}) == -1);
    CHECK(capi_openapi_enable(app, (capi_openapi_options){.swagger_css_url = "//evil.com/x.css"}) == -1);
    CHECK(capi_openapi_enable(app, (capi_openapi_options){.openapi_url = "", .docs_url = "/docs"}) == -1);
    CHECK(capi_openapi_enable(app, (capi_openapi_options){.openapi_url = "/same", .docs_url = "/same"}) == -1);
    CHECK(capi_openapi_enable(app, (capi_openapi_options){.docs_url = "/docs/:id"}) == -1);
    CHECK(capi_openapi_enable(app, (capi_openapi_options){.license_url = "https://x"}) == -1);

    /* Invalid JSON in schema_json / example_json rejected. */
    capi_openapi_body bad_schema = {.schema_json = "{not valid json"};
    capi_openapi_op bad_op1 = {.request_body = &bad_schema};
    CHECK(capi_route_doc(app, CAPI_POST, "/bad1", noop, NULL, &bad_op1) == -1);
    capi_openapi_body non_obj_schema = {.schema_json = "[1,2,3]"};
    capi_openapi_op bad_op2 = {.request_body = &non_obj_schema};
    CHECK(capi_route_doc(app, CAPI_POST, "/bad2", noop, NULL, &bad_op2) == -1);
    capi_openapi_response bad_resp[] = {{.status = 200, .example_json = "{\"a\":}"}};
    capi_openapi_op bad_op3 = {.responses = bad_resp, .nresponses = 1};
    CHECK(capi_route_doc(app, CAPI_GET, "/bad3", noop, NULL, &bad_op3) == -1);

    /* Atomic conflict rollback: /docs already taken must NOT leave /openapi.json registered! */
    CHECK(capi_route(app, CAPI_GET, "/docs", noop, NULL) == 0);
    CHECK(capi_openapi_enable(app, (capi_openapi_options){0}) == -1);
    capi_result r = request_text(app, "GET /openapi.json HTTP/1.1\r\nHost: test\r\n\r\n", 404); capi_result_free(&r);

    /* Succeeds on non-conflicting path, and second enable fails. */
    CHECK(capi_openapi_enable(app, (capi_openapi_options){.docs_url = "/api-docs"}) == 0);
    CHECK(capi_openapi_enable(app, (capi_openapi_options){.docs_url = "/other"}) == -1);
    capi_app_free(app);

    /* Live-app freeze blocks capi_openapi_enable and capi_route_doc. */
    app = capi_app_new(); CHECK(app);
    CHECK(capi_route(app, CAPI_GET, "/ok", noop, NULL) == 0);
    capi_server *srv = capi_server_listen(app, (capi_server_options){.port = 0}); CHECK(srv);
    CHECK(capi_openapi_enable(app, (capi_openapi_options){0}) == -1);
    CHECK(capi_route_doc(app, CAPI_GET, "/late", noop, NULL, NULL) == -1);
    capi_server_free(srv);
    /* Unfrozen after server freed. */
    CHECK(capi_openapi_enable(app, (capi_openapi_options){0}) == 0);
    capi_app_free(app);
}

int main(void) {
    test_auto_discovery();
    test_rich_metadata_and_routers();
    test_custom_urls_security_and_escaping();
    test_validation_conflicts_and_freeze();
    printf("openapi: %u checks passed\n", checks);
    return 0;
}
