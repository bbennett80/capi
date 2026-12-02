#include "internal.h"
#include <errno.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

static int hex(unsigned char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}
static int next_byte(capi_str input, size_t *at, bool plus_space) {
    unsigned char c = (unsigned char)input.data[(*at)++];
    if (plus_space && c == '+') return ' ';
    if (c != '%') return c;
    if (input.len - *at < 2) return -1;
    int a = hex((unsigned char)input.data[*at]), b = hex((unsigned char)input.data[*at + 1]);
    if (a < 0 || b < 0) return -1;
    *at += 2;
    return a * 16 + b;
}
static int key_matches(capi_str input, const char *name) {
    size_t at = 0, n = 0, len = strlen(name);
    bool matches = true;
    while (at < input.len) {
        int c = next_byte(input, &at, true);
        if (c < 0) return -1;
        if (n >= len || (unsigned char)name[n] != (unsigned char)c) matches = false;
        ++n;
    }
    return matches && n == len ? 1 : 0;
}
static int decode(capi_str input, char *out, size_t *len, bool plus_space) {
    size_t at = 0, n = 0;
    while (at < input.len) {
        int c = next_byte(input, &at, plus_space);
        if (c < 0) return -1;
        if (out) out[n] = (char)c;
        ++n;
    }
    if (out) out[n] = 0;
    *len = n;
    return 0;
}
static capi_input_result pairs(capi_ctx *ctx, capi_str input, const char *name, capi_str *value) {
    if (value) *value = (capi_str){NULL, 0};
    if (!ctx || !name || !value) return CAPI_INPUT_ARGUMENT;
    size_t at = 0;
    while (at < input.len) {
        size_t end = at, eq;
        while (end < input.len && input.data[end] != '&') ++end;
        eq = at;
        while (eq < end && input.data[eq] != '=') ++eq;
        int matches = key_matches((capi_str){input.data + at, eq - at}, name);
        if (matches < 0) return CAPI_INPUT_ENCODING;
        if (matches) {
            size_t start = eq < end ? eq + 1 : end, len = 0;
            capi_str raw = {input.data + start, end - start};
            if (decode(raw, NULL, &len, true)) return CAPI_INPUT_ENCODING;
            char *copy = capi_alloc(ctx, len + 1);
            if (!copy) return CAPI_INPUT_NO_MEMORY;
            if (decode(raw, copy, &len, true)) return CAPI_INPUT_ENCODING;
            *value = (capi_str){copy, len};
            return CAPI_INPUT_FOUND;
        }
        at = end + 1;
    }
    return CAPI_INPUT_MISSING;
}
capi_input_result capi_query(capi_ctx *ctx, const char *name, capi_str *value) {
    return pairs(ctx, ctx ? ctx->query : (capi_str){NULL, 0}, name, value);
}
static bool is_form_content_type(const capi_ctx *ctx) {
    capi_str type = capi_header(ctx, "Content-Type");
    size_t end = 0;
    while (end < type.len && type.data[end] != ';') ++end;
    while (end && (type.data[end - 1] == ' ' || type.data[end - 1] == '\t')) --end;
    return CP_CASEEQ_LIT(((capi_str){type.data, end}), "application/x-www-form-urlencoded") != 0;
}
capi_input_result capi_form(capi_ctx *ctx, const char *name, capi_str *value) {
    if (value) *value = (capi_str){NULL, 0};
    if (!ctx || !name || !value) return CAPI_INPUT_ARGUMENT;
    if (!is_form_content_type(ctx)) return CAPI_INPUT_CONTENT_TYPE;
    return pairs(ctx, ctx->body, name, value);
}
capi_input_result capi_param_decoded(capi_ctx *ctx, const char *name, capi_str *value) {
    if (value) *value = (capi_str){NULL, 0};
    if (!ctx || !name || !value) return CAPI_INPUT_ARGUMENT;
    capi_str raw = capi_param(ctx, name);
    if (!raw.data) return CAPI_INPUT_MISSING;
    size_t len = 0;
    if (decode(raw, NULL, &len, false)) return CAPI_INPUT_ENCODING;
    char *copy = capi_alloc(ctx, len + 1);
    if (!copy) return CAPI_INPUT_NO_MEMORY;
    if (decode(raw, copy, &len, false)) return CAPI_INPUT_ENCODING;
    *value = (capi_str){copy, len};
    return CAPI_INPUT_FOUND;
}
static capi_input_result next_pair(capi_ctx *ctx, capi_str input, capi_cursor *cursor, capi_str *name, capi_str *value) {
    if (name) *name = (capi_str){NULL, 0};
    if (value) *value = (capi_str){NULL, 0};
    if (!ctx || !cursor || !name || !value) return CAPI_INPUT_ARGUMENT;
    if (cursor->offset >= input.len) return CAPI_INPUT_MISSING;
    size_t at = cursor->offset, end = at;
    while (end < input.len && input.data[end] != '&') ++end;
    size_t eq = at;
    while (eq < end && input.data[eq] != '=') ++eq;
    capi_str raw_key = {input.data + at, eq - at};
    size_t vstart = eq < end ? eq + 1 : end;
    capi_str raw_val = {input.data + vstart, end - vstart};
    size_t klen = 0, vlen = 0;
    if (decode(raw_key, NULL, &klen, true) || decode(raw_val, NULL, &vlen, true)) return CAPI_INPUT_ENCODING;
    char *buf = capi_alloc(ctx, klen + 1 + vlen + 1);
    if (!buf) return CAPI_INPUT_NO_MEMORY;
    char *kcopy = buf, *vcopy = buf + klen + 1;
    if (decode(raw_key, kcopy, &klen, true) || decode(raw_val, vcopy, &vlen, true)) return CAPI_INPUT_ENCODING;
    cursor->offset = end < input.len ? end + 1 : input.len;
    *name = (capi_str){kcopy, klen};
    *value = (capi_str){vcopy, vlen};
    return CAPI_INPUT_FOUND;
}
capi_input_result capi_query_next(capi_ctx *ctx, capi_cursor *cursor, capi_str *name, capi_str *value) {
    return next_pair(ctx, ctx ? ctx->query : (capi_str){NULL, 0}, cursor, name, value);
}
capi_input_result capi_form_next(capi_ctx *ctx, capi_cursor *cursor, capi_str *name, capi_str *value) {
    if (name) *name = (capi_str){NULL, 0};
    if (value) *value = (capi_str){NULL, 0};
    if (!ctx || !cursor || !name || !value) return CAPI_INPUT_ARGUMENT;
    if (!is_form_content_type(ctx)) return CAPI_INPUT_CONTENT_TYPE;
    return next_pair(ctx, ctx->body, cursor, name, value);
}

/* RFC 6265 Cookie parsing: cursor->offset packs (header_index << 24) | byte_pos. */
enum { COOKIE_SHIFT = 24, COOKIE_MASK = (1U << 24) - 1U };
capi_input_result capi_cookie_next(const capi_ctx *ctx, capi_cursor *cursor, capi_str *name, capi_str *value) {
    if (name) *name = (capi_str){NULL, 0};
    if (value) *value = (capi_str){NULL, 0};
    if (!ctx || !cursor || !name || !value) return CAPI_INPUT_ARGUMENT;
    size_t h = cursor->offset >> COOKIE_SHIFT;
    size_t pos = cursor->offset & COOKIE_MASK;
    while (h < ctx->nheaders) {
        if (!CP_CASEEQ_LIT(ctx->headers[h].name, "cookie")) { ++h; pos = 0; continue; }
        capi_str hdr = ctx->headers[h].value;
        while (pos < hdr.len) {
            while (pos < hdr.len && (hdr.data[pos] == ' ' || hdr.data[pos] == '\t' || hdr.data[pos] == ';')) ++pos;
            if (pos >= hdr.len) break;
            size_t end = pos;
            while (end < hdr.len && hdr.data[end] != ';') ++end;
            size_t eq = pos;
            while (eq < end && hdr.data[eq] != '=') ++eq;
            size_t next_pos = end < hdr.len ? end + 1 : hdr.len;
            if (eq == end) {
                pos = next_pos;
                continue; /* ignore nameless/malformed pair without '=' */
            }
            size_t nstop = eq;
            while (nstop > pos && (hdr.data[nstop - 1] == ' ' || hdr.data[nstop - 1] == '\t')) --nstop;
            size_t vstart = eq + 1, vstop = end;
            while (vstart < vstop && (hdr.data[vstart] == ' ' || hdr.data[vstart] == '\t')) ++vstart;
            while (vstop > vstart && (hdr.data[vstop - 1] == ' ' || hdr.data[vstop - 1] == '\t')) --vstop;
            if (vstop - vstart >= 2 && hdr.data[vstart] == '"' && hdr.data[vstop - 1] == '"') {
                ++vstart; --vstop;
            }
            if (nstop == pos) { pos = next_pos; continue; }
            *name = (capi_str){hdr.data + pos, nstop - pos};
            *value = (capi_str){hdr.data + vstart, vstop - vstart};
            cursor->offset = (next_pos < hdr.len) ? ((h << COOKIE_SHIFT) | next_pos) : ((h + 1) << COOKIE_SHIFT);
            return CAPI_INPUT_FOUND;
        }
        ++h; pos = 0;
    }
    cursor->offset = h << COOKIE_SHIFT;
    return CAPI_INPUT_MISSING;
}

capi_input_result capi_cookie(const capi_ctx *ctx, const char *name, capi_str *value) {
    if (value) *value = (capi_str){NULL, 0};
    if (!ctx || !name || !value) return CAPI_INPUT_ARGUMENT;
    capi_cursor cur = {0};
    capi_str k, v;
    while (capi_cookie_next(ctx, &cur, &k, &v) == CAPI_INPUT_FOUND) {
        if (capi_str_eq(k, name)) { *value = v; return CAPI_INPUT_FOUND; }
    }
    return CAPI_INPUT_MISSING;
}

capi_input_result capi_str_i64(capi_str input, int64_t minimum, int64_t maximum, int64_t *value) {
    if (value) *value = 0;
    if (!value || minimum > maximum || (input.len && !input.data)) return CAPI_INPUT_ARGUMENT;
    if (!input.len) return CAPI_INPUT_VALUE;
    size_t at = 0;
    bool negative = input.data[0] == '-';
    if (negative || input.data[0] == '+') ++at;
    if (at == input.len) return CAPI_INPUT_VALUE;
    uint64_t number = 0, limit = (uint64_t)INT64_MAX + (negative ? 1U : 0U);
    bool overflow = false;
    for (; at < input.len; ++at) {
        unsigned char c = (unsigned char)input.data[at];
        if (c < '0' || c > '9') return CAPI_INPUT_VALUE;
        uint64_t digit = (uint64_t)(c - '0');
        if (number > (limit - digit) / 10) overflow = true;
        if (!overflow) number = number * 10 + digit;
    }
    if (overflow) return CAPI_INPUT_RANGE;
    int64_t result;
    if (negative) result = number == (uint64_t)INT64_MAX + 1 ? INT64_MIN : -(int64_t)number;
    else result = (int64_t)number;
    if (result < minimum || result > maximum) return CAPI_INPUT_RANGE;
    *value = result;
    return CAPI_INPUT_FOUND;
}
static capi_input_result integer(capi_input_result found, capi_str input, int64_t min, int64_t max, int64_t *out) {
    if (out) *out = 0;
    if (!out || min > max) return CAPI_INPUT_ARGUMENT;
    return found == CAPI_INPUT_FOUND ? capi_str_i64(input, min, max, out) : found;
}
capi_input_result capi_param_i64(capi_ctx *ctx, const char *name, int64_t min, int64_t max, int64_t *out) {
    if (!ctx || !name) return integer(CAPI_INPUT_ARGUMENT, (capi_str){NULL, 0}, min, max, out);
    capi_str input = capi_param(ctx, name);
    return integer(input.data ? CAPI_INPUT_FOUND : CAPI_INPUT_MISSING, input, min, max, out);
}
capi_input_result capi_query_i64(capi_ctx *ctx, const char *name, int64_t min, int64_t max, int64_t *out) {
    if (!out || min > max) return integer(CAPI_INPUT_ARGUMENT, (capi_str){NULL, 0}, min, max, out);
    capi_str input;
    capi_input_result found = capi_query(ctx, name, &input);
    return integer(found, input, min, max, out);
}
capi_input_result capi_form_i64(capi_ctx *ctx, const char *name, int64_t min, int64_t max, int64_t *out) {
    if (!out || min > max) return integer(CAPI_INPUT_ARGUMENT, (capi_str){NULL, 0}, min, max, out);
    capi_str input;
    capi_input_result found = capi_form(ctx, name, &input);
    return integer(found, input, min, max, out);
}

capi_input_result capi_str_u64(capi_str input, uint64_t minimum, uint64_t maximum, uint64_t *value) {
    if (value) *value = 0;
    if (!value || minimum > maximum || (input.len && !input.data)) return CAPI_INPUT_ARGUMENT;
    if (!input.len) return CAPI_INPUT_VALUE;
    size_t at = 0;
    if (input.data[0] == '+') ++at;
    if (at == input.len) return CAPI_INPUT_VALUE;
    uint64_t number = 0;
    bool overflow = false;
    for (; at < input.len; ++at) {
        unsigned char c = (unsigned char)input.data[at];
        if (c < '0' || c > '9') return CAPI_INPUT_VALUE;
        uint64_t digit = (uint64_t)(c - '0');
        if (number > (UINT64_MAX - digit) / 10) overflow = true;
        if (!overflow) number = number * 10 + digit;
    }
    if (overflow || number < minimum || number > maximum) return CAPI_INPUT_RANGE;
    *value = number;
    return CAPI_INPUT_FOUND;
}
static capi_input_result uinteger(capi_input_result found, capi_str input, uint64_t min, uint64_t max, uint64_t *out) {
    if (out) *out = 0;
    if (!out || min > max) return CAPI_INPUT_ARGUMENT;
    return found == CAPI_INPUT_FOUND ? capi_str_u64(input, min, max, out) : found;
}
capi_input_result capi_param_u64(capi_ctx *ctx, const char *name, uint64_t min, uint64_t max, uint64_t *out) {
    if (!ctx || !name) return uinteger(CAPI_INPUT_ARGUMENT, (capi_str){NULL, 0}, min, max, out);
    capi_str input = capi_param(ctx, name);
    return uinteger(input.data ? CAPI_INPUT_FOUND : CAPI_INPUT_MISSING, input, min, max, out);
}
capi_input_result capi_query_u64(capi_ctx *ctx, const char *name, uint64_t min, uint64_t max, uint64_t *out) {
    if (!out || min > max) return uinteger(CAPI_INPUT_ARGUMENT, (capi_str){NULL, 0}, min, max, out);
    capi_str input;
    capi_input_result found = capi_query(ctx, name, &input);
    return uinteger(found, input, min, max, out);
}
capi_input_result capi_form_u64(capi_ctx *ctx, const char *name, uint64_t min, uint64_t max, uint64_t *out) {
    if (!out || min > max) return uinteger(CAPI_INPUT_ARGUMENT, (capi_str){NULL, 0}, min, max, out);
    capi_str input;
    capi_input_result found = capi_form(ctx, name, &input);
    return uinteger(found, input, min, max, out);
}

capi_input_result capi_str_f64(capi_str input, double minimum, double maximum, double *value) {
    if (value) *value = 0.0;
    if (!value || isnan(minimum) || isnan(maximum) || minimum > maximum || (input.len && !input.data))
        return CAPI_INPUT_ARGUMENT;
    if (!input.len || input.len > 127) return CAPI_INPUT_VALUE;
    /* Strict grammar: [+-]?([0-9]+(\.[0-9]+)?|\.[0-9]+)([eE][+-]?[0-9]+)? */
    size_t i = 0;
    if (input.data[i] == '+' || input.data[i] == '-') ++i;
    size_t int_digits = 0, frac_digits = 0;
    while (i < input.len && input.data[i] >= '0' && input.data[i] <= '9') { ++i; ++int_digits; }
    if (i < input.len && input.data[i] == '.') {
        ++i;
        while (i < input.len && input.data[i] >= '0' && input.data[i] <= '9') { ++i; ++frac_digits; }
        if (!frac_digits) return CAPI_INPUT_VALUE;
    }
    if (!int_digits && !frac_digits) return CAPI_INPUT_VALUE;
    if (i < input.len && (input.data[i] == 'e' || input.data[i] == 'E')) {
        ++i;
        if (i < input.len && (input.data[i] == '+' || input.data[i] == '-')) ++i;
        size_t exp_digits = 0;
        while (i < input.len && input.data[i] >= '0' && input.data[i] <= '9') { ++i; ++exp_digits; }
        if (!exp_digits) return CAPI_INPUT_VALUE;
    }
    if (i != input.len) return CAPI_INPUT_VALUE;
    char buf[128];
    memcpy(buf, input.data, input.len);
    buf[input.len] = '\0';
    errno = 0;
    char *end = NULL;
    double parsed = strtod(buf, &end);
    if (!end || *end != '\0') return CAPI_INPUT_VALUE;
    if (!isfinite(parsed) || (errno == ERANGE && (parsed == HUGE_VAL || parsed == -HUGE_VAL)))
        return CAPI_INPUT_RANGE;
    if (parsed < minimum || parsed > maximum) return CAPI_INPUT_RANGE;
    *value = parsed;
    return CAPI_INPUT_FOUND;
}
static capi_input_result floating(capi_input_result found, capi_str input, double min, double max, double *out) {
    if (out) *out = 0.0;
    if (!out || isnan(min) || isnan(max) || min > max) return CAPI_INPUT_ARGUMENT;
    return found == CAPI_INPUT_FOUND ? capi_str_f64(input, min, max, out) : found;
}
capi_input_result capi_param_f64(capi_ctx *ctx, const char *name, double min, double max, double *out) {
    if (!ctx || !name) return floating(CAPI_INPUT_ARGUMENT, (capi_str){NULL, 0}, min, max, out);
    capi_str input = capi_param(ctx, name);
    return floating(input.data ? CAPI_INPUT_FOUND : CAPI_INPUT_MISSING, input, min, max, out);
}
capi_input_result capi_query_f64(capi_ctx *ctx, const char *name, double min, double max, double *out) {
    if (!out || isnan(min) || isnan(max) || min > max) return floating(CAPI_INPUT_ARGUMENT, (capi_str){NULL, 0}, min, max, out);
    capi_str input;
    capi_input_result found = capi_query(ctx, name, &input);
    return floating(found, input, min, max, out);
}
capi_input_result capi_form_f64(capi_ctx *ctx, const char *name, double min, double max, double *out) {
    if (!out || isnan(min) || isnan(max) || min > max) return floating(CAPI_INPUT_ARGUMENT, (capi_str){NULL, 0}, min, max, out);
    capi_str input;
    capi_input_result found = capi_form(ctx, name, &input);
    return floating(found, input, min, max, out);
}

capi_input_result capi_str_bool(capi_str input, bool *value) {
    if (value) *value = false;
    if (!value || (input.len && !input.data)) return CAPI_INPUT_ARGUMENT;
    if (capi_str_eq(input, "true") || capi_str_eq(input, "1")) { *value = true; return CAPI_INPUT_FOUND; }
    if (capi_str_eq(input, "false") || capi_str_eq(input, "0")) { *value = false; return CAPI_INPUT_FOUND; }
    return CAPI_INPUT_VALUE;
}
static capi_input_result boolean_val(capi_input_result found, capi_str input, bool *out) {
    if (out) *out = false;
    if (!out) return CAPI_INPUT_ARGUMENT;
    return found == CAPI_INPUT_FOUND ? capi_str_bool(input, out) : found;
}
capi_input_result capi_param_bool(capi_ctx *ctx, const char *name, bool *out) {
    if (!ctx || !name) return boolean_val(CAPI_INPUT_ARGUMENT, (capi_str){NULL, 0}, out);
    capi_str input = capi_param(ctx, name);
    return boolean_val(input.data ? CAPI_INPUT_FOUND : CAPI_INPUT_MISSING, input, out);
}
capi_input_result capi_query_bool(capi_ctx *ctx, const char *name, bool *out) {
    if (!out) return boolean_val(CAPI_INPUT_ARGUMENT, (capi_str){NULL, 0}, out);
    capi_str input;
    capi_input_result found = capi_query(ctx, name, &input);
    return boolean_val(found, input, out);
}
capi_input_result capi_form_bool(capi_ctx *ctx, const char *name, bool *out) {
    if (!out) return boolean_val(CAPI_INPUT_ARGUMENT, (capi_str){NULL, 0}, out);
    capi_str input;
    capi_input_result found = capi_form(ctx, name, &input);
    return boolean_val(found, input, out);
}

const char *capi_input_name(capi_input_result result) {
    switch (result) {
    case CAPI_INPUT_FOUND: return "found";
    case CAPI_INPUT_MISSING: return "missing";
    case CAPI_INPUT_ENCODING: return "encoding";
    case CAPI_INPUT_CONTENT_TYPE: return "content_type";
    case CAPI_INPUT_RANGE: return "range";
    case CAPI_INPUT_NO_MEMORY: return "no_memory";
    case CAPI_INPUT_VALUE: return "value";
    case CAPI_INPUT_ARGUMENT: return "argument";
    }
    return "unknown";
}
