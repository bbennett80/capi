#ifndef CAPI_TEST_SUPPORT_H
#define CAPI_TEST_SUPPORT_H
#include "capi.h"
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned checks;
#define CHECK(expr) do { ++checks; if (!(expr)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #expr); exit(1); } } while (0)
static inline bool bytes_contain(const char *haystack, size_t len, const char *needle) {
    size_t n = strlen(needle);
    if (!n) return true;
    for (size_t i = 0; i + n <= len; ++i)
        if (!memcmp(haystack + i, needle, n)) return true;
    return false;
}
static inline bool response_contains(const capi_result *r, const char *needle) {
    return bytes_contain(r->data, r->len, needle);
}
static inline capi_result request_bytes(capi_app *app, const char *request, size_t len, int status) {
    capi_result r;
    CHECK(capi_dispatch(app, request, len, &r) == 1);
    char prefix[32]; snprintf(prefix, sizeof(prefix), "HTTP/1.1 %d ", status);
    size_t plen = strlen(prefix);
    if (r.len < plen || memcmp(r.data, prefix, plen))
        fprintf(stderr, "unexpected response: %.*s\n", (int)r.len, r.data);
    CHECK(r.len >= plen && !memcmp(r.data, prefix, plen));
    return r;
}
static inline capi_result request_text(capi_app *app, const char *request, int status) {
    return request_bytes(app, request, strlen(request), status);
}
static inline capi_str response_body_view(const capi_result *r) {
    for (size_t i = 0; i + 4 <= r->len; ++i)
        if (!memcmp(r->data + i, "\r\n\r\n", 4))
            return (capi_str){r->data + i + 4, r->len - (i + 4)};
    CHECK(0);
    return (capi_str){NULL, 0};
}
static inline bool body_contains(const capi_result *r, const char *needle) {
    capi_str body = response_body_view(r);
    return bytes_contain(body.data, body.len, needle);
}
static inline void body_equals(const capi_result *r, const char *expected) {
    capi_str body = response_body_view(r);
    size_t len = strlen(expected);
    CHECK(body.len == len && (!len || !memcmp(body.data, expected, len)));
}
#endif
