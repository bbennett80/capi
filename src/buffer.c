#include "internal.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int cp_buf_reserve(cp_buf *b, size_t extra, size_t limit) {
    if (b->len > limit || extra > limit - b->len) return CP_BUF_LIMIT;
    size_t needed = b->len + extra;
    if (needed <= b->cap) return CP_BUF_OK;
    size_t cap = b->cap ? b->cap : 512;
    while (cap < needed) {
        if (cap > limit / 2) { cap = limit; break; }
        cap *= 2;
    }
    char *p = realloc(b->data, cap);
    if (!p) return CP_BUF_OOM;
    b->data = p;
    b->cap = cap;
    return CP_BUF_OK;
}

int cp_buf_append(cp_buf *b, const void *data, size_t len, size_t limit) {
    if (len && !data) return CP_BUF_LIMIT;
    int rc = cp_buf_reserve(b, len, limit);
    if (rc != CP_BUF_OK) return rc;
    if (len) memcpy(b->data + b->len, data, len);
    b->len += len;
    return CP_BUF_OK;
}

int cp_buf_printf(cp_buf *b, size_t limit, const char *fmt, ...) {
    va_list ap, copy;
    va_start(ap, fmt);
    va_copy(copy, ap);
    int n = vsnprintf(NULL, 0, fmt, copy);
    va_end(copy);
    if (n < 0 || (size_t)n >= SIZE_MAX || b->len > limit || (size_t)n > limit - b->len) {
        va_end(ap); return CP_BUF_LIMIT;
    }
    size_t cap_limit = limit < SIZE_MAX ? limit + 1 : SIZE_MAX;
    int rc = cp_buf_reserve(b, (size_t)n + 1, cap_limit);
    if (rc != CP_BUF_OK) { va_end(ap); return rc; }
    vsnprintf(b->data + b->len, (size_t)n + 1, fmt, ap);
    va_end(ap);
    b->len += (size_t)n;
    return CP_BUF_OK;
}

void cp_buf_shrink(cp_buf *b, size_t threshold) {
    if (b->cap > threshold && !b->len) {
        free(b->data);
        b->data = NULL;
        b->cap = 0;
    }
}

int cp_caseeq_n(capi_str v, const char *s, size_t len) {
    if (len != v.len) return 0;
    for (size_t i = 0; i < len; ++i) {
        unsigned char a = (unsigned char)v.data[i], b = (unsigned char)s[i];
        if (a >= 'A' && a <= 'Z') a += 'a' - 'A';
        if (b >= 'A' && b <= 'Z') b += 'a' - 'A';
        if (a != b) return 0;
    }
    return 1;
}

int cp_caseeq(capi_str v, const char *s) {
    return s ? cp_caseeq_n(v, s, strlen(s)) : 0;
}

capi_str capi_str_from(const char *s) {
    return s ? (capi_str){s, strlen(s)} : (capi_str){NULL, 0};
}

bool capi_str_eq(capi_str v, const char *s) {
    return s && v.len == strlen(s) && (!v.len || memcmp(v.data, s, v.len) == 0);
}

bool capi_str_caseeq(capi_str v, const char *s) {
    return s && cp_caseeq_n(v, s, strlen(s)) != 0;
}

char *cp_copystr(const char *s, size_t len) {
    char *p = malloc(len + 1);
    if (p) { if (len) memcpy(p, s, len); p[len] = 0; }
    return p;
}

void *capi_alloc(capi_ctx *ctx, size_t bytes) {
    if (!ctx || !bytes) return NULL;
    size_t alignment = alignof(max_align_t);
    if (bytes > SIZE_MAX - alignment) { cp_fail(ctx, CAPI_ERROR_MEMORY_LIMIT, "capi_alloc", 0); return NULL; }
    size_t size = (bytes + alignment - 1) / alignment * alignment;
    cp_arena *a = ctx->arena;
    if (!a || size > a->cap - a->used) {
        size_t remaining = ctx->app->limits.max_arena_bytes - ctx->arena_reserved;
        if (remaining <= sizeof(*a) || size > remaining - sizeof(*a)) {
            cp_fail(ctx, CAPI_ERROR_MEMORY_LIMIT, "capi_alloc", 0); return NULL;
        }
        size_t capacity = size < 2048 ? 2048 : size;
        if (capacity > remaining - sizeof(*a)) capacity = remaining - sizeof(*a);
        capacity -= capacity % alignment;
        a = malloc(sizeof(*a) + capacity);
        if (!a) { cp_fail(ctx, CAPI_ERROR_OUT_OF_MEMORY, "capi_alloc", ENOMEM); return NULL; }
        a->next = ctx->arena;
        a->used = 0;
        a->cap = capacity;
        ctx->arena = a;
        ctx->arena_reserved += sizeof(*a) + capacity;
        ctx->arena_peak = ctx->arena_reserved;
    }
    void *p = a->data + a->used;
    a->used += size;
    memset(p, 0, bytes);
    return p;
}

void cp_arena_free(cp_arena *a) {
    while (a) { cp_arena *next = a->next; free(a); a = next; }
}

int capi_defer(capi_ctx *ctx, capi_cleanup_fn cleanup, void *data) {
    if (!ctx || !cleanup) { cp_fail(ctx, CAPI_ERROR_ARGUMENT, "capi_defer", 0); return -1; }
    cp_cleanup *entry = capi_alloc(ctx, sizeof(*entry));
    if (!entry) return -1;
    *entry = (cp_cleanup){cleanup, data, ctx->cleanup};
    ctx->cleanup = entry;
    return 0;
}
