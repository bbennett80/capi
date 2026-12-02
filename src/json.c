#include "internal.h"
#include <inttypes.h>
#include <math.h>
#include <string.h>

enum { JSON_MAX_DEPTH = 64 };

/* Reject overlong encodings, surrogate code points, and values > U+10FFFF. */
static size_t utf8(const unsigned char *s, size_t len) {
    unsigned char c = s[0];
    size_t n;
    unsigned value, minimum;
    if (c < 0x80) return 1;
    if (c >= 0xc2 && c <= 0xdf) { n = 2; value = c & 0x1fU; minimum = 0x80; }
    else if (c >= 0xe0 && c <= 0xef) { n = 3; value = c & 0x0fU; minimum = 0x800; }
    else if (c >= 0xf0 && c <= 0xf4) { n = 4; value = c & 0x07U; minimum = 0x10000; }
    else return 0;
    if (n > len) return 0;
    for (size_t i = 1; i < n; ++i) {
        if ((s[i] & 0xc0U) != 0x80) return 0;
        value = value * 64 + (s[i] & 0x3fU);
    }
    return value < minimum || value > 0x10ffff || (value >= 0xd800 && value <= 0xdfff) ? 0 : n;
}

bool capi_utf8_valid(capi_str s) {
    if (s.len && !s.data) return false;
    size_t at = 0;
    while (at < s.len) {
        size_t n = utf8((const unsigned char *)s.data + at, s.len - at);
        if (!n) return false;
        at += n;
    }
    return true;
}

int capi_json_string(capi_ctx *ctx, capi_str s) {
    static const char digits[] = "0123456789abcdef";
    if (!ctx) return -1;
    if (s.len && !s.data) { cp_fail(ctx, CAPI_ERROR_ARGUMENT, "capi_json_string", 0); return -1; }
    if (capi_write(ctx, "\"", 1)) return -1;
    size_t start = 0, at = 0;
    while (at < s.len) {
        unsigned char c = (unsigned char)s.data[at];
        size_t n = utf8((const unsigned char *)s.data + at, s.len - at);
        if (!n) { cp_fail(ctx, CAPI_ERROR_UTF8, "capi_json_string", 0); return -1; }
        if (c < 32 || c == '"' || c == '\\') {
            if (capi_write(ctx, s.data + start, at - start)) return -1;
            char escaped[6] = {'\\', 'u', '0', '0', digits[c >> 4], digits[c & 15]};
            if (c == '"' || c == '\\') { escaped[1] = (char)c; n = 2; }
            else n = 6;
            if (capi_write(ctx, escaped, n)) return -1;
            ++at; start = at;
        } else at += n;
    }
    if (capi_write(ctx, s.data ? s.data + start : NULL, at - start)) return -1;
    return capi_write(ctx, "\"", 1);
}

/* ---- Arena-allocated strict RFC 8259 JSON parser ---- */

typedef struct {
    capi_str key;
    capi_json_val *val;
} json_pair;

struct capi_json_val {
    capi_json_type type;
    union {
        bool boolean;
        capi_str raw;    /* string (decoded) or number (exact RFC 8259 token) */
        struct { capi_json_val **items; size_t len; } array;
        struct { json_pair *pairs; size_t len; } object;
    } as;
};

typedef struct {
    capi_ctx *ctx;
    const char *src;
    size_t len, pos;
    capi_input_result err;
} json_parser;

static void jp_ws(json_parser *p) {
    while (p->pos < p->len) {
        char c = p->src[p->pos];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') ++p->pos;
        else break;
    }
}

static int hex4(const char *s) {
    unsigned val = 0;
    for (int i = 0; i < 4; ++i) {
        unsigned char c = (unsigned char)s[i];
        unsigned d;
        if (c >= '0' && c <= '9') d = (unsigned)(c - '0');
        else if (c >= 'a' && c <= 'f') d = (unsigned)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') d = (unsigned)(c - 'A' + 10);
        else return -1;
        val = (val << 4) | d;
    }
    return (int)val;
}

static size_t encode_utf8(unsigned cp, char out[4]) {
    if (cp < 0x80) { out[0] = (char)cp; return 1; }
    if (cp < 0x800) {
        out[0] = (char)(0xc0 | (cp >> 6));
        out[1] = (char)(0x80 | (cp & 0x3f));
        return 2;
    }
    if (cp < 0x10000) {
        out[0] = (char)(0xe0 | (cp >> 12));
        out[1] = (char)(0x80 | ((cp >> 6) & 0x3f));
        out[2] = (char)(0x80 | (cp & 0x3f));
        return 3;
    }
    out[0] = (char)(0xf0 | (cp >> 18));
    out[1] = (char)(0x80 | ((cp >> 12) & 0x3f));
    out[2] = (char)(0x80 | ((cp >> 6) & 0x3f));
    out[3] = (char)(0x80 | (cp & 0x3f));
    return 4;
}

static bool jp_parse_string(json_parser *p, capi_str *out) {
    if (p->pos >= p->len || p->src[p->pos] != '"') { p->err = CAPI_INPUT_VALUE; return false; }
    size_t start = ++p->pos;
    /* Pass 1: validate UTF-8 + escapes and compute decoded byte length. */
    size_t decoded_len = 0;
    bool has_escape = false;
    while (p->pos < p->len && p->src[p->pos] != '"') {
        unsigned char c = (unsigned char)p->src[p->pos];
        if (c < 0x20) { p->err = CAPI_INPUT_VALUE; return false; }
        if (c == '\\') {
            has_escape = true;
            ++p->pos;
            if (p->pos >= p->len) { p->err = CAPI_INPUT_VALUE; return false; }
            char e = p->src[p->pos++];
            if (e == '"' || e == '\\' || e == '/' || e == 'b' || e == 'f' || e == 'n' || e == 'r' || e == 't') {
                ++decoded_len;
            } else if (e == 'u') {
                if (p->len - p->pos < 4) { p->err = CAPI_INPUT_VALUE; return false; }
                int u1 = hex4(p->src + p->pos);
                if (u1 < 0) { p->err = CAPI_INPUT_VALUE; return false; }
                p->pos += 4;
                unsigned cp = (unsigned)u1;
                if (cp >= 0xd800 && cp <= 0xdbff) {
                    if (p->len - p->pos < 6 || p->src[p->pos] != '\\' || p->src[p->pos + 1] != 'u') {
                        p->err = CAPI_INPUT_ENCODING; return false;
                    }
                    int u2 = hex4(p->src + p->pos + 2);
                    if (u2 < 0xdc00 || u2 > 0xdfff) { p->err = CAPI_INPUT_ENCODING; return false; }
                    p->pos += 6;
                    cp = 0x10000U + (((cp - 0xd800U) << 10) | ((unsigned)u2 - 0xdc00U));
                } else if (cp >= 0xdc00 && cp <= 0xdfff) {
                    p->err = CAPI_INPUT_ENCODING; return false;
                }
                char tmp[4];
                decoded_len += encode_utf8(cp, tmp);
            } else {
                p->err = CAPI_INPUT_VALUE; return false;
            }
        } else {
            size_t n = utf8((const unsigned char *)p->src + p->pos, p->len - p->pos);
            if (!n) { p->err = CAPI_INPUT_ENCODING; return false; }
            p->pos += n;
            decoded_len += n;
        }
    }
    if (p->pos >= p->len || p->src[p->pos] != '"') { p->err = CAPI_INPUT_VALUE; return false; }
    size_t end = p->pos++;
    char *buf = capi_alloc(p->ctx, decoded_len + 1);
    if (!buf) { p->err = CAPI_INPUT_NO_MEMORY; return false; }
    if (!has_escape) {
        if (decoded_len) memcpy(buf, p->src + start, decoded_len);
        *out = (capi_str){buf, decoded_len};
        return true;
    }
    size_t i = start, w = 0;
    while (i < end) {
        if (p->src[i] == '\\') {
            char e = p->src[++i];
            ++i;
            switch (e) {
            case '"': buf[w++] = '"'; break;
            case '\\': buf[w++] = '\\'; break;
            case '/': buf[w++] = '/'; break;
            case 'b': buf[w++] = '\b'; break;
            case 'f': buf[w++] = '\f'; break;
            case 'n': buf[w++] = '\n'; break;
            case 'r': buf[w++] = '\r'; break;
            case 't': buf[w++] = '\t'; break;
            case 'u': {
                unsigned cp = (unsigned)hex4(p->src + i);
                i += 4;
                if (cp >= 0xd800 && cp <= 0xdbff) {
                    unsigned lo = (unsigned)hex4(p->src + i + 2);
                    i += 6;
                    cp = 0x10000U + (((cp - 0xd800U) << 10) | (lo - 0xdc00U));
                }
                char tmp[4];
                size_t n = encode_utf8(cp, tmp);
                memcpy(buf + w, tmp, n);
                w += n;
                break;
            }
            default: break;
            }
        } else {
            buf[w++] = p->src[i++];
        }
    }
    *out = (capi_str){buf, w};
    return true;
}

static capi_json_val *jp_parse_value(json_parser *p, int depth);

typedef struct arr_node { capi_json_val *val; struct arr_node *next; } arr_node;
typedef struct obj_node { capi_str key; capi_json_val *val; struct obj_node *next; } obj_node;

static capi_json_val *jp_parse_array(json_parser *p, int depth) {
    ++p->pos; /* '[' */
    capi_json_val *v = capi_alloc(p->ctx, sizeof(*v));
    if (!v) { p->err = CAPI_INPUT_NO_MEMORY; return NULL; }
    v->type = CAPI_JSON_ARRAY;
    jp_ws(p);
    if (p->pos < p->len && p->src[p->pos] == ']') { ++p->pos; return v; }
    arr_node *head = NULL, *tail = NULL;
    size_t count = 0;
    for (;;) {
        capi_json_val *elem = jp_parse_value(p, depth + 1);
        if (!elem) return NULL;
        arr_node *node = capi_alloc(p->ctx, sizeof(*node));
        if (!node) { p->err = CAPI_INPUT_NO_MEMORY; return NULL; }
        node->val = elem;
        if (tail) tail->next = node;
        else head = node;
        tail = node;
        ++count;
        jp_ws(p);
        if (p->pos < p->len && p->src[p->pos] == ']') { ++p->pos; break; }
        if (p->pos >= p->len || p->src[p->pos] != ',') { p->err = CAPI_INPUT_VALUE; return NULL; }
        ++p->pos;
    }
    capi_json_val **items = capi_alloc(p->ctx, count * sizeof(*items));
    if (!items) { p->err = CAPI_INPUT_NO_MEMORY; return NULL; }
    size_t i = 0;
    for (arr_node *cur = head; cur; cur = cur->next) items[i++] = cur->val;
    v->as.array.items = items;
    v->as.array.len = count;
    return v;
}

static capi_json_val *jp_parse_object(json_parser *p, int depth) {
    ++p->pos; /* '{' */
    capi_json_val *v = capi_alloc(p->ctx, sizeof(*v));
    if (!v) { p->err = CAPI_INPUT_NO_MEMORY; return NULL; }
    v->type = CAPI_JSON_OBJECT;
    jp_ws(p);
    if (p->pos < p->len && p->src[p->pos] == '}') { ++p->pos; return v; }
    obj_node *head = NULL, *tail = NULL;
    size_t count = 0;
    for (;;) {
        jp_ws(p);
        capi_str key;
        if (!jp_parse_string(p, &key)) return NULL;
        jp_ws(p);
        if (p->pos >= p->len || p->src[p->pos] != ':') { p->err = CAPI_INPUT_VALUE; return NULL; }
        ++p->pos;
        capi_json_val *val = jp_parse_value(p, depth + 1);
        if (!val) return NULL;
        obj_node *node = capi_alloc(p->ctx, sizeof(*node));
        if (!node) { p->err = CAPI_INPUT_NO_MEMORY; return NULL; }
        node->key = key;
        node->val = val;
        if (tail) tail->next = node;
        else head = node;
        tail = node;
        ++count;
        jp_ws(p);
        if (p->pos < p->len && p->src[p->pos] == '}') { ++p->pos; break; }
        if (p->pos >= p->len || p->src[p->pos] != ',') { p->err = CAPI_INPUT_VALUE; return NULL; }
        ++p->pos;
    }
    json_pair *pairs = capi_alloc(p->ctx, count * sizeof(*pairs));
    if (!pairs) { p->err = CAPI_INPUT_NO_MEMORY; return NULL; }
    size_t i = 0;
    for (obj_node *cur = head; cur; cur = cur->next) {
        pairs[i].key = cur->key;
        pairs[i].val = cur->val;
        ++i;
    }
    v->as.object.pairs = pairs;
    v->as.object.len = count;
    return v;
}

static capi_json_val *jp_parse_number(json_parser *p) {
    size_t start = p->pos;
    if (p->pos < p->len && p->src[p->pos] == '-') ++p->pos;
    if (p->pos >= p->len) { p->err = CAPI_INPUT_VALUE; return NULL; }
    if (p->src[p->pos] == '0') {
        ++p->pos;
    } else if (p->src[p->pos] >= '1' && p->src[p->pos] <= '9') {
        while (p->pos < p->len && p->src[p->pos] >= '0' && p->src[p->pos] <= '9') ++p->pos;
    } else {
        p->err = CAPI_INPUT_VALUE; return NULL;
    }
    if (p->pos < p->len && p->src[p->pos] == '.') {
        ++p->pos;
        if (p->pos >= p->len || p->src[p->pos] < '0' || p->src[p->pos] > '9') {
            p->err = CAPI_INPUT_VALUE; return NULL;
        }
        while (p->pos < p->len && p->src[p->pos] >= '0' && p->src[p->pos] <= '9') ++p->pos;
    }
    if (p->pos < p->len && (p->src[p->pos] == 'e' || p->src[p->pos] == 'E')) {
        ++p->pos;
        if (p->pos < p->len && (p->src[p->pos] == '+' || p->src[p->pos] == '-')) ++p->pos;
        if (p->pos >= p->len || p->src[p->pos] < '0' || p->src[p->pos] > '9') {
            p->err = CAPI_INPUT_VALUE; return NULL;
        }
        while (p->pos < p->len && p->src[p->pos] >= '0' && p->src[p->pos] <= '9') ++p->pos;
    }
    size_t nlen = p->pos - start;
    char *copy = capi_alloc(p->ctx, nlen + 1);
    capi_json_val *v = copy ? capi_alloc(p->ctx, sizeof(*v)) : NULL;
    if (!v) { p->err = CAPI_INPUT_NO_MEMORY; return NULL; }
    memcpy(copy, p->src + start, nlen);
    v->type = CAPI_JSON_NUMBER;
    v->as.raw = (capi_str){copy, nlen};
    return v;
}

static capi_json_val *jp_parse_value(json_parser *p, int depth) {
    if (depth > JSON_MAX_DEPTH) { p->err = CAPI_INPUT_VALUE; return NULL; }
    jp_ws(p);
    if (p->pos >= p->len) { p->err = CAPI_INPUT_VALUE; return NULL; }
    char c = p->src[p->pos];
    if (c == '{') return jp_parse_object(p, depth);
    if (c == '[') return jp_parse_array(p, depth);
    if (c == '"') {
        capi_str s;
        if (!jp_parse_string(p, &s)) return NULL;
        capi_json_val *v = capi_alloc(p->ctx, sizeof(*v));
        if (!v) { p->err = CAPI_INPUT_NO_MEMORY; return NULL; }
        v->type = CAPI_JSON_STRING;
        v->as.raw = s;
        return v;
    }
    if (c == '-' || (c >= '0' && c <= '9')) return jp_parse_number(p);
    if (p->len - p->pos >= 4 && memcmp(p->src + p->pos, "true", 4) == 0) {
        p->pos += 4;
        capi_json_val *v = capi_alloc(p->ctx, sizeof(*v));
        if (!v) { p->err = CAPI_INPUT_NO_MEMORY; return NULL; }
        v->type = CAPI_JSON_BOOL; v->as.boolean = true; return v;
    }
    if (p->len - p->pos >= 5 && memcmp(p->src + p->pos, "false", 5) == 0) {
        p->pos += 5;
        capi_json_val *v = capi_alloc(p->ctx, sizeof(*v));
        if (!v) { p->err = CAPI_INPUT_NO_MEMORY; return NULL; }
        v->type = CAPI_JSON_BOOL; v->as.boolean = false; return v;
    }
    if (p->len - p->pos >= 4 && memcmp(p->src + p->pos, "null", 4) == 0) {
        p->pos += 4;
        capi_json_val *v = capi_alloc(p->ctx, sizeof(*v));
        if (!v) { p->err = CAPI_INPUT_NO_MEMORY; return NULL; }
        v->type = CAPI_JSON_NULL; return v;
    }
    p->err = CAPI_INPUT_VALUE;
    return NULL;
}

capi_input_result capi_json_parse(capi_ctx *ctx, capi_str input, const capi_json_val **out) {
    if (out) *out = NULL;
    if (!ctx || !out || (input.len && !input.data)) return CAPI_INPUT_ARGUMENT;
    if (!input.len) return CAPI_INPUT_VALUE;
    json_parser p = {.ctx = ctx, .src = input.data, .len = input.len, .pos = 0, .err = CAPI_INPUT_VALUE};
    capi_json_val *root = jp_parse_value(&p, 0);
    if (!root) return p.err;
    jp_ws(&p);
    if (p.pos != p.len) return CAPI_INPUT_VALUE;
    *out = root;
    return CAPI_INPUT_FOUND;
}

static bool is_json_content_type(const capi_ctx *ctx) {
    capi_str type = capi_header(ctx, "Content-Type");
    size_t end = 0;
    while (end < type.len && type.data[end] != ';') ++end;
    while (end && (type.data[end - 1] == ' ' || type.data[end - 1] == '\t')) --end;
    capi_str media = {type.data, end};
    if (CP_CASEEQ_LIT(media, "application/json")) return true;
    /* Accept RFC 6839 structured syntax suffix: application/<subtype>+json */
    if (media.len > 17 && cp_caseeq_n((capi_str){media.data, 12}, "application/", 12) &&
        cp_caseeq_n((capi_str){media.data + media.len - 5, 5}, "+json", 5))
        return true;
    return false;
}

capi_input_result capi_json_body(capi_ctx *ctx, const capi_json_val **out) {
    if (out) *out = NULL;
    if (!ctx || !out) return CAPI_INPUT_ARGUMENT;
    if (!is_json_content_type(ctx)) return CAPI_INPUT_CONTENT_TYPE;
    return capi_json_parse(ctx, capi_body(ctx), out);
}

capi_json_type capi_json_type_of(const capi_json_val *val) {
    return val ? val->type : CAPI_JSON_NULL;
}

size_t capi_json_len(const capi_json_val *val) {
    if (!val) return 0;
    if (val->type == CAPI_JSON_ARRAY) return val->as.array.len;
    if (val->type == CAPI_JSON_OBJECT) return val->as.object.len;
    return 0;
}

const capi_json_val *capi_json_get(const capi_json_val *obj, const char *key) {
    if (!obj || obj->type != CAPI_JSON_OBJECT || !key) return NULL;
    size_t len = strlen(key);
    /* Last duplicate key wins per RFC 8259 / JS conventions? Or first? Let's match capi's first-value-wins convention. */
    for (size_t i = 0; i < obj->as.object.len; ++i) {
        if (obj->as.object.pairs[i].key.len == len &&
            (len == 0 || memcmp(obj->as.object.pairs[i].key.data, key, len) == 0))
            return obj->as.object.pairs[i].val;
    }
    return NULL;
}

const capi_json_val *capi_json_at(const capi_json_val *arr, size_t index) {
    if (!arr || arr->type != CAPI_JSON_ARRAY || index >= arr->as.array.len) return NULL;
    return arr->as.array.items[index];
}

bool capi_json_pair(const capi_json_val *obj, size_t index, capi_str *key, const capi_json_val **val) {
    if (key) *key = (capi_str){NULL, 0};
    if (val) *val = NULL;
    if (!obj || obj->type != CAPI_JSON_OBJECT || index >= obj->as.object.len) return false;
    if (key) *key = obj->as.object.pairs[index].key;
    if (val) *val = obj->as.object.pairs[index].val;
    return true;
}

capi_input_result capi_json_as_str(const capi_json_val *val, capi_str *out) {
    if (out) *out = (capi_str){NULL, 0};
    if (!out) return CAPI_INPUT_ARGUMENT;
    if (!val) return CAPI_INPUT_MISSING;
    if (val->type != CAPI_JSON_STRING) return CAPI_INPUT_VALUE;
    *out = val->as.raw;
    return CAPI_INPUT_FOUND;
}

capi_input_result capi_json_as_i64(const capi_json_val *val, int64_t minimum, int64_t maximum, int64_t *out) {
    if (out) *out = 0;
    if (!out || minimum > maximum) return CAPI_INPUT_ARGUMENT;
    if (!val) return CAPI_INPUT_MISSING;
    if (val->type != CAPI_JSON_NUMBER) return CAPI_INPUT_VALUE;
    return capi_str_i64(val->as.raw, minimum, maximum, out);
}

capi_input_result capi_json_as_u64(const capi_json_val *val, uint64_t minimum, uint64_t maximum, uint64_t *out) {
    if (out) *out = 0;
    if (!out || minimum > maximum) return CAPI_INPUT_ARGUMENT;
    if (!val) return CAPI_INPUT_MISSING;
    if (val->type != CAPI_JSON_NUMBER) return CAPI_INPUT_VALUE;
    return capi_str_u64(val->as.raw, minimum, maximum, out);
}

capi_input_result capi_json_as_f64(const capi_json_val *val, double minimum, double maximum, double *out) {
    if (out) *out = 0.0;
    if (!out || isnan(minimum) || isnan(maximum) || minimum > maximum) return CAPI_INPUT_ARGUMENT;
    if (!val) return CAPI_INPUT_MISSING;
    if (val->type != CAPI_JSON_NUMBER) return CAPI_INPUT_VALUE;
    return capi_str_f64(val->as.raw, minimum, maximum, out);
}

capi_input_result capi_json_as_bool(const capi_json_val *val, bool *out) {
    if (out) *out = false;
    if (!out) return CAPI_INPUT_ARGUMENT;
    if (!val) return CAPI_INPUT_MISSING;
    if (val->type != CAPI_JSON_BOOL) return CAPI_INPUT_VALUE;
    *out = val->as.boolean;
    return CAPI_INPUT_FOUND;
}

capi_input_result capi_json_field_str(const capi_json_val *obj, const char *key, capi_str *out) {
    if (out) *out = (capi_str){NULL, 0};
    if (!key || !out) return CAPI_INPUT_ARGUMENT;
    if (!obj || obj->type != CAPI_JSON_OBJECT) return CAPI_INPUT_VALUE;
    return capi_json_as_str(capi_json_get(obj, key), out);
}

capi_input_result capi_json_field_i64(const capi_json_val *obj, const char *key, int64_t min, int64_t max, int64_t *out) {
    if (out) *out = 0;
    if (!key || !out || min > max) return CAPI_INPUT_ARGUMENT;
    if (!obj || obj->type != CAPI_JSON_OBJECT) return CAPI_INPUT_VALUE;
    return capi_json_as_i64(capi_json_get(obj, key), min, max, out);
}

capi_input_result capi_json_field_u64(const capi_json_val *obj, const char *key, uint64_t min, uint64_t max, uint64_t *out) {
    if (out) *out = 0;
    if (!key || !out || min > max) return CAPI_INPUT_ARGUMENT;
    if (!obj || obj->type != CAPI_JSON_OBJECT) return CAPI_INPUT_VALUE;
    return capi_json_as_u64(capi_json_get(obj, key), min, max, out);
}

capi_input_result capi_json_field_f64(const capi_json_val *obj, const char *key, double min, double max, double *out) {
    if (out) *out = 0.0;
    if (!key || !out || isnan(min) || isnan(max) || min > max) return CAPI_INPUT_ARGUMENT;
    if (!obj || obj->type != CAPI_JSON_OBJECT) return CAPI_INPUT_VALUE;
    return capi_json_as_f64(capi_json_get(obj, key), min, max, out);
}

capi_input_result capi_json_field_bool(const capi_json_val *obj, const char *key, bool *out) {
    if (out) *out = false;
    if (!key || !out) return CAPI_INPUT_ARGUMENT;
    if (!obj || obj->type != CAPI_JSON_OBJECT) return CAPI_INPUT_VALUE;
    return capi_json_as_bool(capi_json_get(obj, key), out);
}

/* ---- Zero-allocation structured JSON response writer ---- */

static int jw_fail(capi_json_writer *w, capi_error_code code, const char *op) {
    if (w) {
        w->failed = true;
        if (w->ctx) cp_fail(w->ctx, code, op, 0);
    }
    return -1;
}

static int jw_before_value(capi_json_writer *w, const char *op) {
    if (!w || !w->ctx || w->failed) return -1;
    if (w->depth > 0) {
        uint64_t bit = UINT64_C(1) << (unsigned)(w->depth - 1);
        if (w->in_object & bit) {
            if (!w->expect_value) return jw_fail(w, CAPI_ERROR_ARGUMENT, op);
            w->expect_value = false;
            return 0;
        }
        if (w->need_comma & bit) {
            if (capi_write(w->ctx, ",", 1)) { w->failed = true; return -1; }
        }
        w->need_comma |= bit;
    } else {
        if (w->need_comma & UINT64_C(1)) return jw_fail(w, CAPI_ERROR_ARGUMENT, op);
        w->need_comma |= UINT64_C(1);
    }
    return 0;
}

int capi_json_begin(capi_json_writer *w, capi_ctx *ctx, int status) {
    if (!w || !ctx) return -1;
    *w = (capi_json_writer){.ctx = ctx};
    if (capi_json(ctx, status, "")) { w->failed = true; return -1; }
    return 0;
}

int capi_json_object_begin(capi_json_writer *w) {
    if (jw_before_value(w, "capi_json_object_begin")) return -1;
    if (w->depth >= JSON_MAX_DEPTH) return jw_fail(w, CAPI_ERROR_ARGUMENT, "capi_json_object_begin");
    if (capi_write(w->ctx, "{", 1)) { w->failed = true; return -1; }
    uint64_t bit = UINT64_C(1) << (unsigned)w->depth;
    w->in_object |= bit;
    w->need_comma &= ~bit;
    ++w->depth;
    return 0;
}

int capi_json_object_end(capi_json_writer *w) {
    if (!w || !w->ctx || w->failed) return -1;
    if (w->depth <= 0 || w->expect_value) return jw_fail(w, CAPI_ERROR_ARGUMENT, "capi_json_object_end");
    uint64_t bit = UINT64_C(1) << (unsigned)(w->depth - 1);
    if (!(w->in_object & bit)) return jw_fail(w, CAPI_ERROR_ARGUMENT, "capi_json_object_end");
    if (capi_write(w->ctx, "}", 1)) { w->failed = true; return -1; }
    --w->depth;
    if (w->depth == 0) w->need_comma |= UINT64_C(1);
    return 0;
}

int capi_json_array_begin(capi_json_writer *w) {
    if (jw_before_value(w, "capi_json_array_begin")) return -1;
    if (w->depth >= JSON_MAX_DEPTH) return jw_fail(w, CAPI_ERROR_ARGUMENT, "capi_json_array_begin");
    if (capi_write(w->ctx, "[", 1)) { w->failed = true; return -1; }
    uint64_t bit = UINT64_C(1) << (unsigned)w->depth;
    w->in_object &= ~bit;
    w->need_comma &= ~bit;
    ++w->depth;
    return 0;
}

int capi_json_array_end(capi_json_writer *w) {
    if (!w || !w->ctx || w->failed) return -1;
    if (w->depth <= 0) return jw_fail(w, CAPI_ERROR_ARGUMENT, "capi_json_array_end");
    uint64_t bit = UINT64_C(1) << (unsigned)(w->depth - 1);
    if (w->in_object & bit) return jw_fail(w, CAPI_ERROR_ARGUMENT, "capi_json_array_end");
    if (capi_write(w->ctx, "]", 1)) { w->failed = true; return -1; }
    --w->depth;
    if (w->depth == 0) w->need_comma |= UINT64_C(1);
    return 0;
}

int capi_json_key(capi_json_writer *w, const char *key) {
    if (!w || !w->ctx || w->failed) return -1;
    if (!key || w->depth <= 0 || w->expect_value) return jw_fail(w, CAPI_ERROR_ARGUMENT, "capi_json_key");
    uint64_t bit = UINT64_C(1) << (unsigned)(w->depth - 1);
    if (!(w->in_object & bit)) return jw_fail(w, CAPI_ERROR_ARGUMENT, "capi_json_key");
    if (w->need_comma & bit) {
        if (capi_write(w->ctx, ",", 1)) { w->failed = true; return -1; }
    }
    w->need_comma |= bit;
    if (capi_json_string(w->ctx, capi_str_from(key)) || capi_write(w->ctx, ":", 1)) {
        w->failed = true; return -1;
    }
    w->expect_value = true;
    return 0;
}

int capi_json_val_str(capi_json_writer *w, capi_str value) {
    if (jw_before_value(w, "capi_json_val_str")) return -1;
    if (capi_json_string(w->ctx, value)) { w->failed = true; return -1; }
    return 0;
}

int capi_json_val_text(capi_json_writer *w, const char *text) {
    if (!text) return capi_json_val_null(w);
    return capi_json_val_str(w, capi_str_from(text));
}

int capi_json_val_i64(capi_json_writer *w, int64_t value) {
    if (jw_before_value(w, "capi_json_val_i64")) return -1;
    if (capi_printf(w->ctx, "%" PRId64, value)) { w->failed = true; return -1; }
    return 0;
}

int capi_json_val_u64(capi_json_writer *w, uint64_t value) {
    if (jw_before_value(w, "capi_json_val_u64")) return -1;
    if (capi_printf(w->ctx, "%" PRIu64, value)) { w->failed = true; return -1; }
    return 0;
}

int capi_json_val_f64(capi_json_writer *w, double value) {
    if (jw_before_value(w, "capi_json_val_f64")) return -1;
    if (!isfinite(value)) return jw_fail(w, CAPI_ERROR_ARGUMENT, "capi_json_val_f64");
    if (capi_printf(w->ctx, "%.17g", value)) { w->failed = true; return -1; }
    return 0;
}

int capi_json_val_bool(capi_json_writer *w, bool value) {
    if (jw_before_value(w, "capi_json_val_bool")) return -1;
    const char *s = value ? "true" : "false";
    if (capi_write(w->ctx, s, value ? 4 : 5)) { w->failed = true; return -1; }
    return 0;
}

int capi_json_val_null(capi_json_writer *w) {
    if (jw_before_value(w, "capi_json_val_null")) return -1;
    if (capi_write(w->ctx, "null", 4)) { w->failed = true; return -1; }
    return 0;
}

int capi_json_val_raw(capi_json_writer *w, capi_str raw_json) {
    if (jw_before_value(w, "capi_json_val_raw")) return -1;
    if (!raw_json.len || !raw_json.data || !capi_utf8_valid(raw_json))
        return jw_fail(w, CAPI_ERROR_ARGUMENT, "capi_json_val_raw");
    if (capi_write(w->ctx, raw_json.data, raw_json.len)) { w->failed = true; return -1; }
    return 0;
}
