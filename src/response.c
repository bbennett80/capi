#define _POSIX_C_SOURCE 200809L
#include "internal.h"
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

void capi_status(capi_ctx *ctx, int status) {
    if (!ctx) return;
    if (status < 200 || status > 599) cp_fail(ctx, CAPI_ERROR_STATUS, "capi_status", 0);
    else ctx->status = status;
}

int capi_response_status(const capi_ctx *ctx) { return ctx ? ctx->status : 0; }

capi_str capi_response_header(const capi_ctx *ctx, const char *name) {
    if (!ctx || !name || !*name) return (capi_str){NULL, 0};
    size_t len = strlen(name);
    for (size_t i = 0; i < ctx->nresponse_headers; ++i)
        if (cp_caseeq_n(ctx->response_headers[i].name, name, len))
            return ctx->response_headers[i].value;
    return (capi_str){NULL, 0};
}

static int put_header(capi_ctx *ctx, const char *name, const char *value, bool replace, const char *op) {
    if (!ctx || ctx->failed) return -1;
    capi_error_code error = CAPI_ERROR_HEADER;
    if (!name || !*name || !value) { error = CAPI_ERROR_ARGUMENT; goto fail; }
    size_t nl = 0;
    for (const char *p = name; *p; ++p, ++nl) if (!cp_token((unsigned char)*p)) goto fail;
    size_t vl = 0;
    for (const char *p = value; *p; ++p, ++vl)
        if (((unsigned char)*p < 32 && *p != '\t') || (unsigned char)*p == 127) goto fail;
    capi_str n = {name, nl};
    if (CP_CASEEQ_LIT(n, "content-length") || CP_CASEEQ_LIT(n, "connection") ||
        CP_CASEEQ_LIT(n, "transfer-encoding") || CP_CASEEQ_LIT(n, "trailer") || CP_CASEEQ_LIT(n, "upgrade")) {
        error = CAPI_ERROR_RESERVED_HEADER; goto fail;
    }
    size_t slot = ctx->nresponse_headers;
    if (replace) {
        for (size_t i = 0; i < ctx->nresponse_headers; ++i)
            if (cp_caseeq_n(ctx->response_headers[i].name, name, nl)) { slot = i; break; }
    }
    error = CAPI_ERROR_HEADER_LIMIT;
    if (slot == CAPI_MAX_HEADERS) goto fail;
    size_t limit = ctx->app->limits.max_header_bytes;
    if (nl > limit - 4 || vl > limit - 4 - nl) goto fail;
    size_t total = nl + vl + 4;
    for (size_t i = 0; i < ctx->nresponse_headers; ++i) {
        if (replace && cp_caseeq_n(ctx->response_headers[i].name, name, nl)) continue;
        total += ctx->response_headers[i].name.len + ctx->response_headers[i].value.len + 4;
    }
    if (total > limit) goto fail;
    /* One arena allocation for both name and value avoids double alignment waste. */
    char *copy = capi_alloc(ctx, nl + 1 + vl + 1);
    if (!copy) return -1;
    char *nc = copy, *vc = copy + nl + 1;
    memcpy(nc, name, nl + 1);
    memcpy(vc, value, vl + 1);
    ctx->response_headers[slot] = (cp_header){{nc, nl}, {vc, vl}};
    if (slot == ctx->nresponse_headers) {
        ++ctx->nresponse_headers;
    } else if (replace) {
        /* Drop any extra duplicate entries previously added via capi_add_header. */
        size_t dst = slot + 1;
        for (size_t src = slot + 1; src < ctx->nresponse_headers; ++src) {
            if (!cp_caseeq_n(ctx->response_headers[src].name, name, nl))
                ctx->response_headers[dst++] = ctx->response_headers[src];
        }
        ctx->nresponse_headers = dst;
    }
    return 0;
fail:
    cp_fail(ctx, error, op, 0); return -1;
}

int capi_set_header(capi_ctx *ctx, const char *name, const char *value) {
    return put_header(ctx, name, value, true, "capi_set_header");
}

int capi_add_header(capi_ctx *ctx, const char *name, const char *value) {
    return put_header(ctx, name, value, false, "capi_add_header");
}

void capi_remove_header(capi_ctx *ctx, const char *name) {
    if (!ctx || !name || !*name) return;
    size_t nl = strlen(name);
    size_t dst = 0;
    for (size_t src = 0; src < ctx->nresponse_headers; ++src) {
        if (!cp_caseeq_n(ctx->response_headers[src].name, name, nl))
            ctx->response_headers[dst++] = ctx->response_headers[src];
    }
    ctx->nresponse_headers = dst;
}

static bool valid_cookie_value(const char *s) {
    for (const char *p = s; *p; ++p) {
        unsigned char c = (unsigned char)*p;
        /* RFC 6265 cookie-octet: US-ASCII excluding CTLs, whitespace, DQUOTE, comma, semicolon, backslash */
        if (c <= 0x20 || c >= 0x7f || c == '"' || c == ',' || c == ';' || c == '\\') return false;
    }
    return true;
}

static bool valid_cookie_attr(const char *s) {
    if (!*s) return false;
    for (const char *p = s; *p; ++p) {
        unsigned char c = (unsigned char)*p;
        if (c < 0x20 || c >= 0x7f || c == ';') return false;
    }
    return true;
}

int capi_set_cookie(capi_ctx *ctx, const char *name, const char *value, capi_cookie_options options) {
    if (!ctx || ctx->failed) return -1;
    if (!name || !*name || !value) {
        cp_fail(ctx, CAPI_ERROR_ARGUMENT, "capi_set_cookie", 0);
        return -1;
    }
    for (const char *p = name; *p; ++p) {
        if (!cp_token((unsigned char)*p)) {
            cp_fail(ctx, CAPI_ERROR_HEADER, "capi_set_cookie", 0);
            return -1;
        }
    }
    if (!valid_cookie_value(value) ||
        (options.path && !valid_cookie_attr(options.path)) ||
        (options.domain && !valid_cookie_attr(options.domain)) ||
        options.same_site < CAPI_SAMESITE_UNSET || options.same_site > CAPI_SAMESITE_NONE) {
        cp_fail(ctx, CAPI_ERROR_HEADER, "capi_set_cookie", 0);
        return -1;
    }
    cp_buf buf = {0};
    size_t limit = ctx->app->limits.max_header_bytes;
    int rc = cp_buf_printf(&buf, limit, "%s=%s", name, value);
    if (rc == CP_BUF_OK && options.path) rc = cp_buf_printf(&buf, limit, "; Path=%s", options.path);
    if (rc == CP_BUF_OK && options.domain) rc = cp_buf_printf(&buf, limit, "; Domain=%s", options.domain);
    if (rc == CP_BUF_OK && options.has_max_age) rc = cp_buf_printf(&buf, limit, "; Max-Age=%" PRId64, options.max_age);
    if (rc == CP_BUF_OK && options.secure) rc = cp_buf_append(&buf, "; Secure", 8, limit);
    if (rc == CP_BUF_OK && options.http_only) rc = cp_buf_append(&buf, "; HttpOnly", 10, limit);
    if (rc == CP_BUF_OK && options.same_site != CAPI_SAMESITE_UNSET) {
        const char *ss = options.same_site == CAPI_SAMESITE_LAX ? "; SameSite=Lax" :
                         options.same_site == CAPI_SAMESITE_STRICT ? "; SameSite=Strict" : "; SameSite=None";
        rc = cp_buf_append(&buf, ss, strlen(ss), limit);
    }
    if (rc == CP_BUF_OK) rc = cp_buf_append(&buf, "", 1, limit < SIZE_MAX ? limit + 1 : SIZE_MAX);
    if (rc != CP_BUF_OK) {
        free(buf.data);
        cp_fail(ctx, rc == CP_BUF_LIMIT ? CAPI_ERROR_HEADER_LIMIT : CAPI_ERROR_OUT_OF_MEMORY,
                "capi_set_cookie", rc == CP_BUF_OOM ? ENOMEM : 0);
        return -1;
    }
    int added = capi_add_header(ctx, "Set-Cookie", buf.data);
    free(buf.data);
    return added;
}

int capi_write(capi_ctx *ctx, const void *bytes, size_t len) {
    if (!ctx || ctx->failed) return -1;
    if (len && !bytes) { cp_fail(ctx, CAPI_ERROR_ARGUMENT, "capi_write", 0); return -1; }
    if (len > ctx->app->limits.max_response_bytes - ctx->output->len) {
        cp_fail(ctx, CAPI_ERROR_RESPONSE_LIMIT, "capi_write", 0); return -1;
    }
    int rc = cp_buf_append(ctx->output, bytes, len, ctx->app->limits.max_response_bytes);
    if (rc != CP_BUF_OK) {
        cp_fail(ctx, rc == CP_BUF_LIMIT ? CAPI_ERROR_RESPONSE_LIMIT : CAPI_ERROR_OUT_OF_MEMORY,
                "capi_write", rc == CP_BUF_OOM ? ENOMEM : 0);
        return -1;
    }
    return 0;
}

int capi_printf(capi_ctx *ctx, const char *format, ...) {
    va_list ap, copy;
    if (!ctx || ctx->failed) return -1;
    if (!format) { cp_fail(ctx, CAPI_ERROR_ARGUMENT, "capi_printf", 0); return -1; }
    va_start(ap, format); va_copy(copy, ap);
    int n = vsnprintf(NULL, 0, format, copy);
    va_end(copy);
    if (n < 0) { va_end(ap); cp_fail(ctx, CAPI_ERROR_FORMAT, "capi_printf", 0); return -1; }
    size_t limit = ctx->app->limits.max_response_bytes;
    if ((size_t)n > limit - ctx->output->len) {
        va_end(ap); cp_fail(ctx, CAPI_ERROR_RESPONSE_LIMIT, "capi_printf", 0); return -1;
    }
    size_t cap_limit = limit < SIZE_MAX ? limit + 1 : SIZE_MAX;
    int rc = cp_buf_reserve(ctx->output, (size_t)n + 1, cap_limit);
    if (rc != CP_BUF_OK) {
        va_end(ap);
        cp_fail(ctx, rc == CP_BUF_LIMIT ? CAPI_ERROR_RESPONSE_LIMIT : CAPI_ERROR_OUT_OF_MEMORY,
                "capi_printf", rc == CP_BUF_OOM ? ENOMEM : 0);
        return -1;
    }
    vsnprintf(ctx->output->data + ctx->output->len, (size_t)n + 1, format, ap);
    va_end(ap);
    ctx->output->len += (size_t)n;
    return 0;
}

static int typed(capi_ctx *ctx, int status, const char *type, const char *body) {
    if (!ctx) return -1;
    capi_status(ctx, status);
    if (capi_set_header(ctx, "Content-Type", type)) return -1;
    ctx->output->len = 0;
    return capi_write(ctx, body, body ? strlen(body) : 0);
}
int capi_text(capi_ctx *ctx, int status, const char *text) { return typed(ctx, status, "text/plain; charset=utf-8", text); }
int capi_html(capi_ctx *ctx, int status, const char *html) { return typed(ctx, status, "text/html; charset=utf-8", html); }
int capi_json(capi_ctx *ctx, int status, const char *json) { return typed(ctx, status, "application/json; charset=utf-8", json); }
int capi_redirect(capi_ctx *ctx, int status, const char *location) {
    if (!ctx) return -1;
    if (status < 300 || status > 399 || status == 304) { cp_fail(ctx, CAPI_ERROR_STATUS, "capi_redirect", 0); return -1; }
    capi_status(ctx, status);
    ctx->output->len = 0;
    return capi_set_header(ctx, "Location", location);
}

const char *cp_reason(int status) {
    switch (status) {
    case 200: return "OK"; case 201: return "Created"; case 202: return "Accepted";
    case 204: return "No Content"; case 205: return "Reset Content"; case 206: return "Partial Content";
    case 301: return "Moved Permanently"; case 302: return "Found"; case 303: return "See Other";
    case 304: return "Not Modified"; case 307: return "Temporary Redirect"; case 308: return "Permanent Redirect";
    case 400: return "Bad Request"; case 401: return "Unauthorized"; case 403: return "Forbidden";
    case 404: return "Not Found"; case 405: return "Method Not Allowed"; case 408: return "Request Timeout";
    case 409: return "Conflict"; case 410: return "Gone"; case 413: return "Content Too Large";
    case 415: return "Unsupported Media Type"; case 417: return "Expectation Failed";
    case 422: return "Unprocessable Content"; case 429: return "Too Many Requests";
    case 431: return "Request Header Fields Too Large"; case 500: return "Internal Server Error";
    case 501: return "Not Implemented"; case 503: return "Service Unavailable";
    case 505: return "HTTP Version Not Supported"; default: return "Response";
    }
}

static size_t format_u64(char out[24], uint64_t value) {
    char tmp[24];
    size_t n = 0;
    do { tmp[n++] = (char)('0' + (value % 10)); value /= 10; } while (value);
    for (size_t i = 0; i < n; ++i) out[i] = tmp[n - 1 - i];
    return n;
}

static size_t cached_http_date(char out[48]) {
    static _Thread_local time_t last_sec = (time_t)-1;
    static _Thread_local char cached[48];
    static _Thread_local size_t cached_len;
    time_t now = time(NULL);
    if (now != last_sec) {
        struct tm utc;
        static const char *days[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
        static const char *months[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
        if (gmtime_r(&now, &utc)) {
            int n = snprintf(cached, sizeof(cached), "Date: %s, %02d %s %04d %02d:%02d:%02d GMT\r\n",
                             days[utc.tm_wday], utc.tm_mday, months[utc.tm_mon],
                             utc.tm_year + 1900, utc.tm_hour, utc.tm_min, utc.tm_sec);
            cached_len = n > 0 && (size_t)n < sizeof(cached) ? (size_t)n : 0;
            last_sec = now;
        } else {
            cached_len = 0;
        }
    }
    if (cached_len) memcpy(out, cached, cached_len);
    return cached_len;
}

int cp_serialize_head(capi_ctx *ctx, cp_buf *head, size_t *body_length) {
    size_t limit = ctx->app->limits.max_header_bytes + 1024;
    bool nobody = ctx->status == 204 || ctx->status == 304 || ctx->status == 205;
    size_t length = nobody ? 0 : ctx->output->len;
    if (body_length) *body_length = (!nobody && !capi_str_eq(ctx->method, "HEAD")) ? length : 0;

    char status_line[96];
    const char *text = cp_reason(ctx->status);
    int slen = snprintf(status_line, sizeof(status_line), "HTTP/1.%d %d %s\r\n",
                        ctx->http10 ? 0 : 1, ctx->status, text);
    if (slen < 0 || (size_t)slen >= sizeof(status_line)) return CP_BUF_LIMIT;
    int rc = cp_buf_append(head, status_line, (size_t)slen, limit);
    if (rc != CP_BUF_OK) return rc;

    bool has_date = false;
    for (size_t i = 0; i < ctx->nresponse_headers; ++i) {
        cp_header h = ctx->response_headers[i];
        has_date |= CP_CASEEQ_LIT(h.name, "date") != 0;
        if ((rc = cp_buf_append(head, h.name.data, h.name.len, limit)) != CP_BUF_OK ||
            (rc = cp_buf_append(head, ": ", 2, limit)) != CP_BUF_OK ||
            (rc = cp_buf_append(head, h.value.data, h.value.len, limit)) != CP_BUF_OK ||
            (rc = cp_buf_append(head, "\r\n", 2, limit)) != CP_BUF_OK) return rc;
    }
    if (!has_date) {
        char date[48];
        size_t dlen = cached_http_date(date);
        if (dlen && (rc = cp_buf_append(head, date, dlen, limit)) != CP_BUF_OK) return rc;
    }
    if (ctx->status != 204 && ctx->status != 304) {
        char digits[24];
        size_t n = format_u64(digits, (uint64_t)length);
        if ((rc = cp_buf_append(head, "Content-Length: ", 16, limit)) != CP_BUF_OK ||
            (rc = cp_buf_append(head, digits, n, limit)) != CP_BUF_OK ||
            (rc = cp_buf_append(head, "\r\n", 2, limit)) != CP_BUF_OK) return rc;
    }
    const char *conn = ctx->close ? "Connection: close\r\n\r\n" : "Connection: keep-alive\r\n\r\n";
    return cp_buf_append(head, conn, ctx->close ? 21 : 26, limit);
}

int cp_serialize(capi_ctx *ctx, cp_buf *wire) {
    size_t limit = ctx->app->limits.max_response_bytes + ctx->app->limits.max_header_bytes + 1024;
    size_t body_len = 0;
    int rc = cp_serialize_head(ctx, wire, &body_len);
    if (rc != CP_BUF_OK) return rc;
    if (body_len) return cp_buf_append(wire, ctx->output->data, body_len, limit);
    return CP_BUF_OK;
}
