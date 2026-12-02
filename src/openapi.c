#include "internal.h"
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    OA_MAX_TAGS = 32,
    OA_MAX_PARAMS = 64,
    OA_MAX_FIELDS = 128,
    OA_MAX_RESPONSES = 32,
    OA_MAX_SERVERS = 16,
    OA_MAX_SECURITY = 16,
    OA_JSON_DEPTH = 64
};

static const char OA_DEFAULT_JS[] =
    "https://cdn.jsdelivr.net/npm/swagger-ui-dist@5/swagger-ui-bundle.js";
static const char OA_DEFAULT_CSS[] =
    "https://cdn.jsdelivr.net/npm/swagger-ui-dist@5/swagger-ui.css";

typedef struct {
    char *name;
    capi_param_in in;
    capi_schema_type type;
    char *description;
    char *format;
    char *example;
    bool required;
    bool has_minimum;
    int64_t minimum;
    bool has_maximum;
    int64_t maximum;
    size_t min_length;
    size_t max_length;
} oa_param;

typedef struct {
    char *name;
    capi_schema_type type;
    char *description;
    char *format;
    char *example;
    bool required;
    size_t min_length;
    size_t max_length;
} oa_field;

typedef struct {
    char *description;
    char *content_type;
    oa_field *fields;
    size_t nfields;
    char *schema_json;
    char *example_json;
    bool required;
} oa_body;

typedef struct {
    int status;
    char *description;
    char *content_type;
    oa_field *fields;
    size_t nfields;
    bool is_array;
    char *schema_json;
    char *example_json;
} oa_response;

struct cp_route_doc {
    char *summary;
    char *description;
    char *operation_id;
    char **tags;
    size_t ntags;
    oa_param *params;
    size_t nparams;
    oa_body *request_body;
    oa_response *responses;
    size_t nresponses;
    char *security_scheme;
    bool deprecated;
    bool exclude;
};

typedef struct {
    char *name;
    char *description;
} oa_tag;

typedef struct {
    char *url;
    char *description;
} oa_server;

typedef struct {
    char *name;
    capi_security_kind kind;
    char *param_name;
    char *bearer_format;
    char *description;
} oa_security;

struct cp_openapi {
    char *title;
    char *version;
    char *description;
    char *terms_of_service;
    char *contact_name;
    char *contact_url;
    char *contact_email;
    char *license_name;
    char *license_url;
    oa_server *servers;
    size_t nservers;
    oa_tag *tags;
    size_t ntags;
    oa_security *security;
    size_t nsecurity;
    char *openapi_url;
    char *docs_url;
    char *swagger_js_url;
    char *swagger_css_url;
    char *swagger_favicon_url;
    bool disable_try_it_out;
};

static int set_err(char *error, size_t cap, const char *msg) {
    if (error && cap) snprintf(error, cap, "%s", msg);
    return -1;
}

static bool valid_utf8_opt(const char *s) {
    return !s || capi_utf8_valid(capi_str_from(s));
}

static bool valid_utf8_req(const char *s) {
    return s && *s && capi_utf8_valid(capi_str_from(s));
}

static char *dup_opt(const char *s, bool *oom) {
    if (!s) return NULL;
    char *copy = cp_copystr(s, strlen(s));
    if (!copy) *oom = true;
    return copy;
}

/* Strict RFC 8259 JSON syntax validator for schema_json / example_json. */
static void skip_ws(const char **p) {
    while (**p == ' ' || **p == '\t' || **p == '\r' || **p == '\n') ++(*p);
}

static bool valid_hex4(const char *p) {
    for (int i = 0; i < 4; ++i) {
        char c = p[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F')))
            return false;
    }
    return true;
}

static bool parse_json_string(const char **p) {
    if (**p != '"') return false;
    ++(*p);
    while (**p && **p != '"') {
        unsigned char c = (unsigned char)**p;
        if (c < 0x20) return false;
        if (c == '\\') {
            ++(*p);
            char e = **p;
            if (e == '"' || e == '\\' || e == '/' || e == 'b' || e == 'f' || e == 'n' || e == 'r' || e == 't') {
                ++(*p);
            } else if (e == 'u' && valid_hex4(*p + 1)) {
                *p += 5;
            } else {
                return false;
            }
        } else {
            ++(*p);
        }
    }
    if (**p != '"') return false;
    ++(*p);
    return true;
}

static bool parse_json_value(const char **p, int depth);

static bool parse_json_number(const char **p) {
    if (**p == '-') ++(*p);
    if (**p == '0') {
        ++(*p);
    } else if (**p >= '1' && **p <= '9') {
        while (**p >= '0' && **p <= '9') ++(*p);
    } else {
        return false;
    }
    if (**p == '.') {
        ++(*p);
        if (!(**p >= '0' && **p <= '9')) return false;
        while (**p >= '0' && **p <= '9') ++(*p);
    }
    if (**p == 'e' || **p == 'E') {
        ++(*p);
        if (**p == '+' || **p == '-') ++(*p);
        if (!(**p >= '0' && **p <= '9')) return false;
        while (**p >= '0' && **p <= '9') ++(*p);
    }
    return true;
}

static bool parse_json_value(const char **p, int depth) {
    if (depth > OA_JSON_DEPTH) return false;
    skip_ws(p);
    if (**p == '{') {
        ++(*p);
        skip_ws(p);
        if (**p == '}') { ++(*p); return true; }
        for (;;) {
            skip_ws(p);
            if (!parse_json_string(p)) return false;
            skip_ws(p);
            if (**p != ':') return false;
            ++(*p);
            if (!parse_json_value(p, depth + 1)) return false;
            skip_ws(p);
            if (**p == '}') { ++(*p); return true; }
            if (**p != ',') return false;
            ++(*p);
        }
    }
    if (**p == '[') {
        ++(*p);
        skip_ws(p);
        if (**p == ']') { ++(*p); return true; }
        for (;;) {
            if (!parse_json_value(p, depth + 1)) return false;
            skip_ws(p);
            if (**p == ']') { ++(*p); return true; }
            if (**p != ',') return false;
            ++(*p);
        }
    }
    if (**p == '"') return parse_json_string(p);
    if (**p == '-' || (**p >= '0' && **p <= '9')) return parse_json_number(p);
    if (strncmp(*p, "true", 4) == 0) { *p += 4; return true; }
    if (strncmp(*p, "false", 5) == 0) { *p += 5; return true; }
    if (strncmp(*p, "null", 4) == 0) { *p += 4; return true; }
    return false;
}

static bool valid_json(const char *s, bool require_object) {
    if (!valid_utf8_req(s)) return false;
    const char *p = s;
    skip_ws(&p);
    if (require_object && *p != '{') return false;
    if (!parse_json_value(&p, 0)) return false;
    skip_ws(&p);
    return *p == '\0';
}

static bool valid_asset_url(const char *url) {
    if (!valid_utf8_req(url)) return false;
    for (const char *p = url; *p; ++p) {
        unsigned char c = (unsigned char)*p;
        if (c <= 32 || c == 127) return false;
    }
    if (strncmp(url, "https://", 8) == 0 && url[8] != '\0') return true;
    if (strncmp(url, "http://", 7) == 0 && url[7] != '\0') return true;
    if (url[0] == '/' && url[1] != '/') return true;
    return false;
}

static bool valid_static_endpoint(const char *path) {
    if (!path || path[0] != '/' || strlen(path) > 4096) return false;
    for (const char *p = path; *p; ++p) {
        unsigned char c = (unsigned char)*p;
        if (c <= 32 || c == 127 || c == '?' || c == '#') return false;
        if ((*p == ':' || *p == '*') && (p == path || p[-1] == '/')) return false;
    }
    return true;
}

static bool valid_schema_type(capi_schema_type t) {
    return t >= CAPI_SCHEMA_STRING && t <= CAPI_SCHEMA_OBJECT;
}

static bool valid_param_in(capi_param_in in) {
    return in >= CAPI_PARAM_PATH && in <= CAPI_PARAM_COOKIE;
}

static void free_fields(oa_field *fields, size_t n) {
    if (!fields) return;
    for (size_t i = 0; i < n; ++i) {
        free(fields[i].name);
        free(fields[i].description);
        free(fields[i].format);
        free(fields[i].example);
    }
    free(fields);
}

static void free_body(oa_body *b) {
    if (!b) return;
    free(b->description);
    free(b->content_type);
    free_fields(b->fields, b->nfields);
    free(b->schema_json);
    free(b->example_json);
    free(b);
}

void cp_route_doc_free(cp_route_doc *doc) {
    if (!doc) return;
    free(doc->summary);
    free(doc->description);
    free(doc->operation_id);
    if (doc->tags) {
        for (size_t i = 0; i < doc->ntags; ++i) free(doc->tags[i]);
        free(doc->tags);
    }
    if (doc->params) {
        for (size_t i = 0; i < doc->nparams; ++i) {
            free(doc->params[i].name);
            free(doc->params[i].description);
            free(doc->params[i].format);
            free(doc->params[i].example);
        }
        free(doc->params);
    }
    free_body(doc->request_body);
    if (doc->responses) {
        for (size_t i = 0; i < doc->nresponses; ++i) {
            free(doc->responses[i].description);
            free(doc->responses[i].content_type);
            free_fields(doc->responses[i].fields, doc->responses[i].nfields);
            free(doc->responses[i].schema_json);
            free(doc->responses[i].example_json);
        }
        free(doc->responses);
    }
    free(doc->security_scheme);
    free(doc);
}

void cp_openapi_free(cp_openapi *oa) {
    if (!oa) return;
    free(oa->title);
    free(oa->version);
    free(oa->description);
    free(oa->terms_of_service);
    free(oa->contact_name);
    free(oa->contact_url);
    free(oa->contact_email);
    free(oa->license_name);
    free(oa->license_url);
    if (oa->servers) {
        for (size_t i = 0; i < oa->nservers; ++i) {
            free(oa->servers[i].url);
            free(oa->servers[i].description);
        }
        free(oa->servers);
    }
    if (oa->tags) {
        for (size_t i = 0; i < oa->ntags; ++i) {
            free(oa->tags[i].name);
            free(oa->tags[i].description);
        }
        free(oa->tags);
    }
    if (oa->security) {
        for (size_t i = 0; i < oa->nsecurity; ++i) {
            free(oa->security[i].name);
            free(oa->security[i].param_name);
            free(oa->security[i].bearer_format);
            free(oa->security[i].description);
        }
        free(oa->security);
    }
    free(oa->openapi_url);
    free(oa->docs_url);
    free(oa->swagger_js_url);
    free(oa->swagger_css_url);
    free(oa->swagger_favicon_url);
    free(oa);
}

static oa_field *copy_fields_pub(const capi_openapi_field *src, size_t n, char *err, size_t cap) {
    if (!n) return NULL;
    if (!src || n > OA_MAX_FIELDS) {
        set_err(err, cap, "invalid OpenAPI field list");
        return NULL;
    }
    oa_field *out = calloc(n, sizeof(*out));
    if (!out) { set_err(err, cap, "out of memory"); return NULL; }
    bool oom = false;
    for (size_t i = 0; i < n; ++i) {
        if (!valid_utf8_req(src[i].name) || !valid_schema_type(src[i].type) ||
            !valid_utf8_opt(src[i].description) || !valid_utf8_opt(src[i].format) ||
            !valid_utf8_opt(src[i].example) ||
            (src[i].max_length && src[i].min_length > src[i].max_length)) {
            free_fields(out, n);
            set_err(err, cap, "invalid OpenAPI field descriptor");
            return NULL;
        }
        out[i].name = dup_opt(src[i].name, &oom);
        out[i].type = src[i].type;
        out[i].description = dup_opt(src[i].description, &oom);
        out[i].format = dup_opt(src[i].format, &oom);
        out[i].example = dup_opt(src[i].example, &oom);
        out[i].required = src[i].required;
        out[i].min_length = src[i].min_length;
        out[i].max_length = src[i].max_length;
        if (oom) { free_fields(out, n); set_err(err, cap, "out of memory"); return NULL; }
    }
    return out;
}

static oa_field *clone_fields_int(const oa_field *src, size_t n) {
    if (!n) return NULL;
    oa_field *out = calloc(n, sizeof(*out));
    if (!out) return NULL;
    bool oom = false;
    for (size_t i = 0; i < n; ++i) {
        out[i].name = dup_opt(src[i].name, &oom);
        out[i].type = src[i].type;
        out[i].description = dup_opt(src[i].description, &oom);
        out[i].format = dup_opt(src[i].format, &oom);
        out[i].example = dup_opt(src[i].example, &oom);
        out[i].required = src[i].required;
        out[i].min_length = src[i].min_length;
        out[i].max_length = src[i].max_length;
        if (oom) { free_fields(out, n); return NULL; }
    }
    return out;
}

cp_route_doc *cp_route_doc_copy(const capi_openapi_op *op, char *error, size_t error_cap) {
    if (!op) return NULL;
    if (!valid_utf8_opt(op->summary) || !valid_utf8_opt(op->description) ||
        !valid_utf8_opt(op->operation_id) || !valid_utf8_opt(op->security_scheme) ||
        (op->security_scheme && !*op->security_scheme) ||
        (op->ntags && (!op->tags || op->ntags > OA_MAX_TAGS)) ||
        (op->nparams && (!op->params || op->nparams > OA_MAX_PARAMS)) ||
        (op->nresponses && (!op->responses || op->nresponses > OA_MAX_RESPONSES))) {
        set_err(error, error_cap, "invalid OpenAPI operation metadata");
        return NULL;
    }
    cp_route_doc *doc = calloc(1, sizeof(*doc));
    if (!doc) { set_err(error, error_cap, "out of memory"); return NULL; }
    bool oom = false;
    doc->summary = dup_opt(op->summary, &oom);
    doc->description = dup_opt(op->description, &oom);
    doc->operation_id = dup_opt(op->operation_id, &oom);
    doc->security_scheme = dup_opt(op->security_scheme, &oom);
    doc->deprecated = op->deprecated;
    doc->exclude = op->exclude;
    if (oom) goto fail_oom;

    if (op->ntags) {
        doc->tags = calloc(op->ntags, sizeof(*doc->tags));
        if (!doc->tags) goto fail_oom;
        for (size_t i = 0; i < op->ntags; ++i) {
            if (!valid_utf8_req(op->tags[i])) {
                set_err(error, error_cap, "invalid OpenAPI tag name");
                goto fail;
            }
            doc->tags[i] = dup_opt(op->tags[i], &oom);
            if (oom) goto fail_oom;
            doc->ntags = i + 1;
        }
    }

    if (op->nparams) {
        doc->params = calloc(op->nparams, sizeof(*doc->params));
        if (!doc->params) goto fail_oom;
        doc->nparams = op->nparams;
        for (size_t i = 0; i < op->nparams; ++i) {
            const capi_openapi_param *sp = &op->params[i];
            if (!valid_utf8_req(sp->name) || !valid_param_in(sp->in) ||
                !valid_schema_type(sp->type) || !valid_utf8_opt(sp->description) ||
                !valid_utf8_opt(sp->format) || !valid_utf8_opt(sp->example) ||
                (sp->has_minimum && sp->has_maximum && sp->minimum > sp->maximum) ||
                (sp->max_length && sp->min_length > sp->max_length)) {
                set_err(error, error_cap, "invalid OpenAPI parameter descriptor");
                goto fail;
            }
            doc->params[i].name = dup_opt(sp->name, &oom);
            doc->params[i].in = sp->in;
            doc->params[i].type = sp->type;
            doc->params[i].description = dup_opt(sp->description, &oom);
            doc->params[i].format = dup_opt(sp->format, &oom);
            doc->params[i].example = dup_opt(sp->example, &oom);
            doc->params[i].required = sp->in == CAPI_PARAM_PATH ? true : sp->required;
            doc->params[i].has_minimum = sp->has_minimum;
            doc->params[i].minimum = sp->minimum;
            doc->params[i].has_maximum = sp->has_maximum;
            doc->params[i].maximum = sp->maximum;
            doc->params[i].min_length = sp->min_length;
            doc->params[i].max_length = sp->max_length;
            if (oom) goto fail_oom;
        }
    }

    if (op->request_body) {
        const capi_openapi_body *sb = op->request_body;
        if (!valid_utf8_opt(sb->description) || !valid_utf8_opt(sb->content_type) ||
            (sb->content_type && !*sb->content_type)) {
            set_err(error, error_cap, "invalid OpenAPI request body metadata");
            goto fail;
        }
        if (sb->schema_json && !valid_json(sb->schema_json, true)) {
            set_err(error, error_cap, "invalid schema_json in request body");
            goto fail;
        }
        if (sb->example_json && !valid_json(sb->example_json, false)) {
            set_err(error, error_cap, "invalid example_json in request body");
            goto fail;
        }
        doc->request_body = calloc(1, sizeof(*doc->request_body));
        if (!doc->request_body) goto fail_oom;
        doc->request_body->description = dup_opt(sb->description, &oom);
        doc->request_body->content_type = dup_opt(sb->content_type ? sb->content_type : "application/json", &oom);
        doc->request_body->schema_json = dup_opt(sb->schema_json, &oom);
        doc->request_body->example_json = dup_opt(sb->example_json, &oom);
        doc->request_body->required = sb->required;
        if (oom) goto fail_oom;
        if (sb->nfields) {
            doc->request_body->fields = copy_fields_pub(sb->fields, sb->nfields, error, error_cap);
            if (!doc->request_body->fields) goto fail;
            doc->request_body->nfields = sb->nfields;
        }
    }

    if (op->nresponses) {
        doc->responses = calloc(op->nresponses, sizeof(*doc->responses));
        if (!doc->responses) goto fail_oom;
        doc->nresponses = op->nresponses;
        for (size_t i = 0; i < op->nresponses; ++i) {
            const capi_openapi_response *sr = &op->responses[i];
            if (sr->status < 100 || sr->status > 599 ||
                !valid_utf8_opt(sr->description) || !valid_utf8_opt(sr->content_type) ||
                (sr->content_type && !*sr->content_type)) {
                set_err(error, error_cap, "invalid OpenAPI response descriptor");
                goto fail;
            }
            if (sr->schema_json && !valid_json(sr->schema_json, true)) {
                set_err(error, error_cap, "invalid schema_json in response");
                goto fail;
            }
            if (sr->example_json && !valid_json(sr->example_json, false)) {
                set_err(error, error_cap, "invalid example_json in response");
                goto fail;
            }
            doc->responses[i].status = sr->status;
            doc->responses[i].description = dup_opt(sr->description, &oom);
            doc->responses[i].content_type = dup_opt(sr->content_type, &oom);
            doc->responses[i].is_array = sr->is_array;
            doc->responses[i].schema_json = dup_opt(sr->schema_json, &oom);
            doc->responses[i].example_json = dup_opt(sr->example_json, &oom);
            if (oom) goto fail_oom;
            if (sr->nfields) {
                doc->responses[i].fields = copy_fields_pub(sr->fields, sr->nfields, error, error_cap);
                if (!doc->responses[i].fields) goto fail;
                doc->responses[i].nfields = sr->nfields;
            }
        }
    }
    return doc;
fail_oom:
    set_err(error, error_cap, "out of memory");
fail:
    cp_route_doc_free(doc);
    return NULL;
}

cp_route_doc *cp_route_doc_clone(const cp_route_doc *src) {
    if (!src) return NULL;
    cp_route_doc *doc = calloc(1, sizeof(*doc));
    if (!doc) return NULL;
    bool oom = false;
    doc->summary = dup_opt(src->summary, &oom);
    doc->description = dup_opt(src->description, &oom);
    doc->operation_id = dup_opt(src->operation_id, &oom);
    doc->security_scheme = dup_opt(src->security_scheme, &oom);
    doc->deprecated = src->deprecated;
    doc->exclude = src->exclude;
    if (oom) goto fail;

    if (src->ntags) {
        doc->tags = calloc(src->ntags, sizeof(*doc->tags));
        if (!doc->tags) goto fail;
        for (size_t i = 0; i < src->ntags; ++i) {
            doc->tags[i] = dup_opt(src->tags[i], &oom);
            if (oom) goto fail;
            doc->ntags = i + 1;
        }
    }

    if (src->nparams) {
        doc->params = calloc(src->nparams, sizeof(*doc->params));
        if (!doc->params) goto fail;
        doc->nparams = src->nparams;
        for (size_t i = 0; i < src->nparams; ++i) {
            doc->params[i].name = dup_opt(src->params[i].name, &oom);
            doc->params[i].in = src->params[i].in;
            doc->params[i].type = src->params[i].type;
            doc->params[i].description = dup_opt(src->params[i].description, &oom);
            doc->params[i].format = dup_opt(src->params[i].format, &oom);
            doc->params[i].example = dup_opt(src->params[i].example, &oom);
            doc->params[i].required = src->params[i].required;
            doc->params[i].has_minimum = src->params[i].has_minimum;
            doc->params[i].minimum = src->params[i].minimum;
            doc->params[i].has_maximum = src->params[i].has_maximum;
            doc->params[i].maximum = src->params[i].maximum;
            doc->params[i].min_length = src->params[i].min_length;
            doc->params[i].max_length = src->params[i].max_length;
            if (oom) goto fail;
        }
    }

    if (src->request_body) {
        doc->request_body = calloc(1, sizeof(*doc->request_body));
        if (!doc->request_body) goto fail;
        doc->request_body->description = dup_opt(src->request_body->description, &oom);
        doc->request_body->content_type = dup_opt(src->request_body->content_type, &oom);
        doc->request_body->schema_json = dup_opt(src->request_body->schema_json, &oom);
        doc->request_body->example_json = dup_opt(src->request_body->example_json, &oom);
        doc->request_body->required = src->request_body->required;
        if (oom) goto fail;
        if (src->request_body->nfields) {
            doc->request_body->fields = clone_fields_int(src->request_body->fields, src->request_body->nfields);
            if (!doc->request_body->fields) goto fail;
            doc->request_body->nfields = src->request_body->nfields;
        }
    }

    if (src->nresponses) {
        doc->responses = calloc(src->nresponses, sizeof(*doc->responses));
        if (!doc->responses) goto fail;
        doc->nresponses = src->nresponses;
        for (size_t i = 0; i < src->nresponses; ++i) {
            doc->responses[i].status = src->responses[i].status;
            doc->responses[i].description = dup_opt(src->responses[i].description, &oom);
            doc->responses[i].content_type = dup_opt(src->responses[i].content_type, &oom);
            doc->responses[i].is_array = src->responses[i].is_array;
            doc->responses[i].schema_json = dup_opt(src->responses[i].schema_json, &oom);
            doc->responses[i].example_json = dup_opt(src->responses[i].example_json, &oom);
            if (oom) goto fail;
            if (src->responses[i].nfields) {
                doc->responses[i].fields = clone_fields_int(src->responses[i].fields, src->responses[i].nfields);
                if (!doc->responses[i].fields) goto fail;
                doc->responses[i].nfields = src->responses[i].nfields;
            }
        }
    }
    return doc;
fail:
    cp_route_doc_free(doc);
    return NULL;
}

cp_route_doc *cp_route_doc_merge_router(const cp_route_doc *src, const char *const *tags,
                                        size_t ntags, const char *security_scheme) {
    cp_route_doc *doc = src ? cp_route_doc_clone(src) : calloc(1, sizeof(*doc));
    if (!doc) return NULL;
    if (ntags) {
        size_t cap = doc->ntags + ntags;
        char **merged = calloc(cap, sizeof(*merged));
        if (!merged) { cp_route_doc_free(doc); return NULL; }
        size_t count = 0;
        /* Outer router tags come first, then route tags, deduplicated. */
        for (size_t i = 0; i < ntags; ++i) {
            bool dup = false;
            for (size_t j = 0; j < count; ++j) if (!strcmp(merged[j], tags[i])) { dup = true; break; }
            if (dup) continue;
            merged[count] = cp_copystr(tags[i], strlen(tags[i]));
            if (!merged[count]) {
                for (size_t j = 0; j < count; ++j) free(merged[j]);
                free(merged);
                cp_route_doc_free(doc);
                return NULL;
            }
            ++count;
        }
        for (size_t i = 0; i < doc->ntags; ++i) {
            bool dup = false;
            for (size_t j = 0; j < count; ++j) if (!strcmp(merged[j], doc->tags[i])) { dup = true; break; }
            if (dup) { free(doc->tags[i]); continue; }
            merged[count++] = doc->tags[i];
        }
        free(doc->tags);
        doc->tags = merged;
        doc->ntags = count;
    }
    if (security_scheme && !doc->security_scheme) {
        doc->security_scheme = cp_copystr(security_scheme, strlen(security_scheme));
        if (!doc->security_scheme) { cp_route_doc_free(doc); return NULL; }
    }
    return doc;
}

int capi_route_doc(capi_app *app, capi_method method, const char *path,
                   capi_handler handler, void *data, const capi_openapi_op *doc) {
    if (!app || cp_app_frozen(app)) return -1;
    cp_route_doc *copied = NULL;
    if (doc) {
        copied = cp_route_doc_copy(doc, app->error, sizeof(app->error));
        if (!copied) return -1;
    }
    int rc = cp_route_register(app, method, path, handler, data, NULL, 0, copied);
    cp_route_doc_free(copied);
    return rc;
}

/* ---- Buffer formatting helpers ---- */

static int buf_str(cp_buf *b, size_t limit, const char *s) {
    return cp_buf_append(b, s, strlen(s), limit);
}

static int buf_json_str_n(cp_buf *b, size_t limit, const char *s, size_t len, bool js_script) {
    static const char hex[] = "0123456789abcdef";
    int rc = cp_buf_append(b, "\"", 1, limit);
    if (rc != CP_BUF_OK) return rc;
    size_t span = 0;
    for (size_t i = 0; i < len; ++i) {
        unsigned char c = (unsigned char)s[i];
        bool esc = (c == '"' || c == '\\' || c < 0x20 ||
                    (js_script && (c == '<' || c == '>' || c == '&' || c == '/')));
        if (!esc) continue;
        if (i > span) {
            rc = cp_buf_append(b, s + span, i - span, limit);
            if (rc != CP_BUF_OK) return rc;
        }
        char tmp[6];
        size_t tlen = 2;
        if (c == '"') { tmp[0] = '\\'; tmp[1] = '"'; }
        else if (c == '\\') { tmp[0] = '\\'; tmp[1] = '\\'; }
        else if (c == '\b') { tmp[0] = '\\'; tmp[1] = 'b'; }
        else if (c == '\f') { tmp[0] = '\\'; tmp[1] = 'f'; }
        else if (c == '\n') { tmp[0] = '\\'; tmp[1] = 'n'; }
        else if (c == '\r') { tmp[0] = '\\'; tmp[1] = 'r'; }
        else if (c == '\t') { tmp[0] = '\\'; tmp[1] = 't'; }
        else if (c == '/') { tmp[0] = '\\'; tmp[1] = '/'; }
        else {
            tmp[0] = '\\'; tmp[1] = 'u'; tmp[2] = '0'; tmp[3] = '0';
            tmp[4] = hex[c >> 4]; tmp[5] = hex[c & 0x0f];
            tlen = 6;
        }
        rc = cp_buf_append(b, tmp, tlen, limit);
        if (rc != CP_BUF_OK) return rc;
        span = i + 1;
    }
    if (len > span) {
        rc = cp_buf_append(b, s + span, len - span, limit);
        if (rc != CP_BUF_OK) return rc;
    }
    return cp_buf_append(b, "\"", 1, limit);
}

static int buf_json_str(cp_buf *b, size_t limit, const char *s) {
    return buf_json_str_n(b, limit, s, strlen(s), false);
}

static int buf_html_str(cp_buf *b, size_t limit, const char *s) {
    size_t len = strlen(s), span = 0;
    for (size_t i = 0; i < len; ++i) {
        const char *rep = NULL;
        switch (s[i]) {
            case '&': rep = "&amp;"; break;
            case '<': rep = "&lt;"; break;
            case '>': rep = "&gt;"; break;
            case '"': rep = "&quot;"; break;
            case '\'': rep = "&#39;"; break;
            default: break;
        }
        if (!rep) continue;
        if (i > span) {
            int rc = cp_buf_append(b, s + span, i - span, limit);
            if (rc != CP_BUF_OK) return rc;
        }
        int rc = buf_str(b, limit, rep);
        if (rc != CP_BUF_OK) return rc;
        span = i + 1;
    }
    return len > span ? cp_buf_append(b, s + span, len - span, limit) : CP_BUF_OK;
}

/* ---- Route collection from segment trie ---- */

typedef struct {
    enum { SEG_LITERAL, SEG_PARAM, SEG_WILDCARD } kind;
    const char *literal;
    size_t literal_len;
} walk_seg;

typedef struct {
    char *path;
    capi_method method;
    const cp_route *route;
} collected_op;

typedef struct {
    collected_op *items;
    size_t count, cap;
    walk_seg segs[130];
    size_t nsegs;
} collector;

static void free_collected(collector *col) {
    for (size_t i = 0; i < col->count; ++i) free(col->items[i].path);
    free(col->items);
}

static char *build_openapi_path(const collector *col, const cp_route *route) {
    if (!col->nsegs) return cp_copystr("/", 1);
    size_t total = 0, pidx = 0;
    for (size_t i = 0; i < col->nsegs; ++i) {
        total += 1;
        if (col->segs[i].kind == SEG_LITERAL) total += col->segs[i].literal_len;
        else {
            if (pidx >= route->nparams) return NULL;
            total += 2 + route->name_lens[pidx++];
        }
    }
    char *out = malloc(total + 1);
    if (!out) return NULL;
    size_t pos = 0;
    pidx = 0;
    for (size_t i = 0; i < col->nsegs; ++i) {
        out[pos++] = '/';
        if (col->segs[i].kind == SEG_LITERAL) {
            if (col->segs[i].literal_len) {
                memcpy(out + pos, col->segs[i].literal, col->segs[i].literal_len);
                pos += col->segs[i].literal_len;
            }
        } else {
            out[pos++] = '{';
            memcpy(out + pos, route->names[pidx], route->name_lens[pidx]);
            pos += route->name_lens[pidx++];
            out[pos++] = '}';
        }
    }
    out[pos] = '\0';
    return out;
}

static int push_op(collector *col, capi_method method, const cp_route *route) {
    if (route->doc && route->doc->exclude) return 0;
    if (col->count == col->cap) {
        size_t next = col->cap ? col->cap * 2 : 16;
        collected_op *grown = realloc(col->items, next * sizeof(*grown));
        if (!grown) return -1;
        col->items = grown;
        col->cap = next;
    }
    char *path = build_openapi_path(col, route);
    if (!path) return -1;
    col->items[col->count++] = (collected_op){path, method, route};
    return 0;
}

static int walk_trie(const cp_node *node, collector *col) {
    if (!node) return 0;
    for (int m = CAPI_GET; m < CAPI_ANY; ++m) {
        const cp_route *r = node->routes[m] ? node->routes[m] : node->routes[CAPI_ANY];
        if (r && push_op(col, (capi_method)m, r) != 0) return -1;
    }
    if (col->nsegs < 130) {
        for (const cp_node *child = node->children; child; child = child->sibling) {
            col->segs[col->nsegs++] = (walk_seg){SEG_LITERAL, child->literal, child->literal_len};
            int rc = walk_trie(child, col);
            --col->nsegs;
            if (rc) return -1;
        }
        if (node->param) {
            col->segs[col->nsegs++] = (walk_seg){SEG_PARAM, NULL, 0};
            int rc = walk_trie(node->param, col);
            --col->nsegs;
            if (rc) return -1;
        }
        if (node->wildcard) {
            col->segs[col->nsegs++] = (walk_seg){SEG_WILDCARD, NULL, 0};
            int rc = walk_trie(node->wildcard, col);
            --col->nsegs;
            if (rc) return -1;
        }
    }
    return 0;
}

static int cmp_ops(const void *a, const void *b) {
    const collected_op *x = a, *y = b;
    int d = strcmp(x->path, y->path);
    if (d != 0) return d;
    return (int)x->method - (int)y->method;
}

/* ---- OpenAPI 3.1.0 JSON serialization ---- */

static const char *schema_type_name(capi_schema_type t) {
    static const char *const names[] = {"string", "integer", "number", "boolean", "array", "object"};
    return valid_schema_type(t) ? names[t] : "string";
}

static const char *param_in_name(capi_param_in in) {
    static const char *const names[] = {"path", "query", "header", "cookie"};
    return valid_param_in(in) ? names[in] : "query";
}

static const char *method_lower(capi_method m) {
    static const char *const names[] = {"get", "post", "put", "patch", "delete", "head", "options"};
    return (m >= CAPI_GET && m < CAPI_ANY) ? names[m] : "get";
}

#define TRY(expr) do { int _rc = (expr); if (_rc != CP_BUF_OK) return _rc; } while (0)

static int emit_fields_schema(cp_buf *b, size_t limit, const oa_field *fields, size_t nfields, bool is_array) {
    if (is_array) TRY(buf_str(b, limit, "{\"type\":\"array\",\"items\":"));
    TRY(buf_str(b, limit, "{\"type\":\"object\",\"properties\":{"));
    bool any_required = false;
    for (size_t i = 0; i < nfields; ++i) {
        if (i) TRY(buf_str(b, limit, ","));
        TRY(buf_json_str(b, limit, fields[i].name));
        TRY(buf_str(b, limit, ":{\"type\":"));
        TRY(buf_json_str(b, limit, schema_type_name(fields[i].type)));
        if (fields[i].format) {
            TRY(buf_str(b, limit, ",\"format\":"));
            TRY(buf_json_str(b, limit, fields[i].format));
        }
        if (fields[i].description) {
            TRY(buf_str(b, limit, ",\"description\":"));
            TRY(buf_json_str(b, limit, fields[i].description));
        }
        if (fields[i].min_length) TRY(cp_buf_printf(b, limit, ",\"minLength\":%zu", fields[i].min_length));
        if (fields[i].max_length) TRY(cp_buf_printf(b, limit, ",\"maxLength\":%zu", fields[i].max_length));
        if (fields[i].example) {
            TRY(buf_str(b, limit, ",\"example\":"));
            TRY(buf_json_str(b, limit, fields[i].example));
        }
        TRY(buf_str(b, limit, "}"));
        if (fields[i].required) any_required = true;
    }
    TRY(buf_str(b, limit, "}"));
    if (any_required) {
        TRY(buf_str(b, limit, ",\"required\":["));
        bool first = true;
        for (size_t i = 0; i < nfields; ++i) {
            if (!fields[i].required) continue;
            if (!first) TRY(buf_str(b, limit, ","));
            TRY(buf_json_str(b, limit, fields[i].name));
            first = false;
        }
        TRY(buf_str(b, limit, "]"));
    }
    TRY(buf_str(b, limit, "}"));
    if (is_array) TRY(buf_str(b, limit, "}"));
    return CP_BUF_OK;
}

static int emit_param(cp_buf *b, size_t limit, const oa_param *p) {
    TRY(buf_str(b, limit, "{\"name\":"));
    TRY(buf_json_str(b, limit, p->name));
    TRY(buf_str(b, limit, ",\"in\":"));
    TRY(buf_json_str(b, limit, param_in_name(p->in)));
    if (p->description) {
        TRY(buf_str(b, limit, ",\"description\":"));
        TRY(buf_json_str(b, limit, p->description));
    }
    if (p->required || p->in == CAPI_PARAM_PATH) TRY(buf_str(b, limit, ",\"required\":true"));
    TRY(buf_str(b, limit, ",\"schema\":{\"type\":"));
    TRY(buf_json_str(b, limit, schema_type_name(p->type)));
    if (p->format) {
        TRY(buf_str(b, limit, ",\"format\":"));
        TRY(buf_json_str(b, limit, p->format));
    }
    if (p->has_minimum) TRY(cp_buf_printf(b, limit, ",\"minimum\":%" PRId64, p->minimum));
    if (p->has_maximum) TRY(cp_buf_printf(b, limit, ",\"maximum\":%" PRId64, p->maximum));
    if (p->min_length) TRY(cp_buf_printf(b, limit, ",\"minLength\":%zu", p->min_length));
    if (p->max_length) TRY(cp_buf_printf(b, limit, ",\"maxLength\":%zu", p->max_length));
    TRY(buf_str(b, limit, "}"));
    if (p->example) {
        TRY(buf_str(b, limit, ",\"example\":"));
        TRY(buf_json_str(b, limit, p->example));
    }
    TRY(buf_str(b, limit, "}"));
    return CP_BUF_OK;
}

static const oa_param *find_path_param(const cp_route_doc *doc, const char *name) {
    if (!doc) return NULL;
    for (size_t i = 0; i < doc->nparams; ++i)
        if (doc->params[i].in == CAPI_PARAM_PATH && !strcmp(doc->params[i].name, name))
            return &doc->params[i];
    return NULL;
}

static int emit_operation(cp_buf *b, size_t limit, const cp_route *route) {
    const cp_route_doc *doc = route->doc;
    TRY(buf_str(b, limit, "{"));
    bool comma = false;
    if (doc && doc->ntags) {
        TRY(buf_str(b, limit, "\"tags\":["));
        for (size_t i = 0; i < doc->ntags; ++i) {
            if (i) TRY(buf_str(b, limit, ","));
            TRY(buf_json_str(b, limit, doc->tags[i]));
        }
        TRY(buf_str(b, limit, "]"));
        comma = true;
    }
    if (doc && doc->summary) {
        if (comma) TRY(buf_str(b, limit, ","));
        TRY(buf_str(b, limit, "\"summary\":"));
        TRY(buf_json_str(b, limit, doc->summary));
        comma = true;
    }
    if (doc && doc->description) {
        if (comma) TRY(buf_str(b, limit, ","));
        TRY(buf_str(b, limit, "\"description\":"));
        TRY(buf_json_str(b, limit, doc->description));
        comma = true;
    }
    if (doc && doc->operation_id) {
        if (comma) TRY(buf_str(b, limit, ","));
        TRY(buf_str(b, limit, "\"operationId\":"));
        TRY(buf_json_str(b, limit, doc->operation_id));
        comma = true;
    }
    if (doc && doc->deprecated) {
        if (comma) TRY(buf_str(b, limit, ","));
        TRY(buf_str(b, limit, "\"deprecated\":true"));
        comma = true;
    }
    if (doc && doc->security_scheme) {
        if (comma) TRY(buf_str(b, limit, ","));
        TRY(buf_str(b, limit, "\"security\":[{"));
        TRY(buf_json_str(b, limit, doc->security_scheme));
        TRY(buf_str(b, limit, ":[]}]"));
        comma = true;
    }

    /* Parameters: auto-discovered path captures (enriched if present in doc) + other doc params. */
    size_t extra_params = 0;
    if (doc) {
        for (size_t i = 0; i < doc->nparams; ++i) {
            if (doc->params[i].in != CAPI_PARAM_PATH) ++extra_params;
        }
    }
    if (route->nparams || extra_params) {
        if (comma) TRY(buf_str(b, limit, ","));
        TRY(buf_str(b, limit, "\"parameters\":["));
        bool pcomma = false;
        for (size_t i = 0; i < route->nparams; ++i) {
            if (pcomma) TRY(buf_str(b, limit, ","));
            const oa_param *custom = find_path_param(doc, route->names[i]);
            if (custom) {
                TRY(emit_param(b, limit, custom));
            } else {
                oa_param auto_p = {0};
                auto_p.name = route->names[i];
                auto_p.in = CAPI_PARAM_PATH;
                auto_p.type = CAPI_SCHEMA_STRING;
                auto_p.required = true;
                TRY(emit_param(b, limit, &auto_p));
            }
            pcomma = true;
        }
        if (doc) {
            for (size_t i = 0; i < doc->nparams; ++i) {
                if (doc->params[i].in == CAPI_PARAM_PATH) continue;
                if (pcomma) TRY(buf_str(b, limit, ","));
                TRY(emit_param(b, limit, &doc->params[i]));
                pcomma = true;
            }
        }
        TRY(buf_str(b, limit, "]"));
        comma = true;
    }

    if (doc && doc->request_body) {
        const oa_body *rb = doc->request_body;
        if (comma) TRY(buf_str(b, limit, ","));
        TRY(buf_str(b, limit, "\"requestBody\":{"));
        bool bcomma = false;
        if (rb->description) {
            TRY(buf_str(b, limit, "\"description\":"));
            TRY(buf_json_str(b, limit, rb->description));
            bcomma = true;
        }
        if (rb->required) {
            if (bcomma) TRY(buf_str(b, limit, ","));
            TRY(buf_str(b, limit, "\"required\":true"));
            bcomma = true;
        }
        if (bcomma) TRY(buf_str(b, limit, ","));
        TRY(buf_str(b, limit, "\"content\":{"));
        TRY(buf_json_str(b, limit, rb->content_type));
        TRY(buf_str(b, limit, ":{"));
        bool mcomma = false;
        if (rb->schema_json) {
            TRY(buf_str(b, limit, "\"schema\":"));
            TRY(buf_str(b, limit, rb->schema_json));
            mcomma = true;
        } else if (rb->nfields) {
            TRY(buf_str(b, limit, "\"schema\":"));
            TRY(emit_fields_schema(b, limit, rb->fields, rb->nfields, false));
            mcomma = true;
        } else {
            TRY(buf_str(b, limit, "\"schema\":{\"type\":\"object\"}"));
            mcomma = true;
        }
        if (rb->example_json) {
            if (mcomma) TRY(buf_str(b, limit, ","));
            TRY(buf_str(b, limit, "\"example\":"));
            TRY(buf_str(b, limit, rb->example_json));
        }
        TRY(buf_str(b, limit, "}}}"));
        comma = true;
    }

    if (comma) TRY(buf_str(b, limit, ","));
    TRY(buf_str(b, limit, "\"responses\":{"));
    if (doc && doc->nresponses) {
        for (size_t i = 0; i < doc->nresponses; ++i) {
            const oa_response *resp = &doc->responses[i];
            if (i) TRY(buf_str(b, limit, ","));
            TRY(cp_buf_printf(b, limit, "\"%d\":{\"description\":", resp->status));
            const char *desc = resp->description ? resp->description : cp_reason(resp->status);
            TRY(buf_json_str(b, limit, desc));
            bool has_body = resp->schema_json || resp->nfields || resp->example_json || resp->content_type;
            if (has_body && resp->status != 204 && resp->status != 304) {
                const char *ctype = resp->content_type ? resp->content_type : "application/json";
                TRY(buf_str(b, limit, ",\"content\":{"));
                TRY(buf_json_str(b, limit, ctype));
                TRY(buf_str(b, limit, ":{"));
                bool mcomma = false;
                if (resp->schema_json) {
                    TRY(buf_str(b, limit, "\"schema\":"));
                    TRY(buf_str(b, limit, resp->schema_json));
                    mcomma = true;
                } else if (resp->nfields) {
                    TRY(buf_str(b, limit, "\"schema\":"));
                    TRY(emit_fields_schema(b, limit, resp->fields, resp->nfields, resp->is_array));
                    mcomma = true;
                }
                if (resp->example_json) {
                    if (mcomma) TRY(buf_str(b, limit, ","));
                    TRY(buf_str(b, limit, "\"example\":"));
                    TRY(buf_str(b, limit, resp->example_json));
                }
                TRY(buf_str(b, limit, "}}"));
            }
            TRY(buf_str(b, limit, "}"));
        }
    } else {
        TRY(buf_str(b, limit, "\"200\":{\"description\":\"Successful Response\"}"));
    }
    TRY(buf_str(b, limit, "}}"));
    return CP_BUF_OK;
}

static int serialize_openapi(const capi_app *app, cp_buf *b, size_t limit) {
    const cp_openapi *oa = app->openapi;
    const char *title = (oa && oa->title) ? oa->title : "capi API";
    const char *version = (oa && oa->version) ? oa->version : CAPI_VERSION;

    TRY(buf_str(b, limit, "{\"openapi\":\"3.1.0\",\"info\":{\"title\":"));
    TRY(buf_json_str(b, limit, title));
    TRY(buf_str(b, limit, ",\"version\":"));
    TRY(buf_json_str(b, limit, version));
    if (oa && oa->description) {
        TRY(buf_str(b, limit, ",\"description\":"));
        TRY(buf_json_str(b, limit, oa->description));
    }
    if (oa && oa->terms_of_service) {
        TRY(buf_str(b, limit, ",\"termsOfService\":"));
        TRY(buf_json_str(b, limit, oa->terms_of_service));
    }
    if (oa && (oa->contact_name || oa->contact_url || oa->contact_email)) {
        TRY(buf_str(b, limit, ",\"contact\":{"));
        bool cc = false;
        if (oa->contact_name) {
            TRY(buf_str(b, limit, "\"name\":"));
            TRY(buf_json_str(b, limit, oa->contact_name));
            cc = true;
        }
        if (oa->contact_url) {
            if (cc) TRY(buf_str(b, limit, ","));
            TRY(buf_str(b, limit, "\"url\":"));
            TRY(buf_json_str(b, limit, oa->contact_url));
            cc = true;
        }
        if (oa->contact_email) {
            if (cc) TRY(buf_str(b, limit, ","));
            TRY(buf_str(b, limit, "\"email\":"));
            TRY(buf_json_str(b, limit, oa->contact_email));
        }
        TRY(buf_str(b, limit, "}"));
    }
    if (oa && oa->license_name) {
        TRY(buf_str(b, limit, ",\"license\":{\"name\":"));
        TRY(buf_json_str(b, limit, oa->license_name));
        if (oa->license_url) {
            TRY(buf_str(b, limit, ",\"url\":"));
            TRY(buf_json_str(b, limit, oa->license_url));
        }
        TRY(buf_str(b, limit, "}"));
    }
    TRY(buf_str(b, limit, "}"));

    if (oa && oa->nservers) {
        TRY(buf_str(b, limit, ",\"servers\":["));
        for (size_t i = 0; i < oa->nservers; ++i) {
            if (i) TRY(buf_str(b, limit, ","));
            TRY(buf_str(b, limit, "{\"url\":"));
            TRY(buf_json_str(b, limit, oa->servers[i].url));
            if (oa->servers[i].description) {
                TRY(buf_str(b, limit, ",\"description\":"));
                TRY(buf_json_str(b, limit, oa->servers[i].description));
            }
            TRY(buf_str(b, limit, "}"));
        }
        TRY(buf_str(b, limit, "]"));
    }

    if (oa && oa->ntags) {
        TRY(buf_str(b, limit, ",\"tags\":["));
        for (size_t i = 0; i < oa->ntags; ++i) {
            if (i) TRY(buf_str(b, limit, ","));
            TRY(buf_str(b, limit, "{\"name\":"));
            TRY(buf_json_str(b, limit, oa->tags[i].name));
            if (oa->tags[i].description) {
                TRY(buf_str(b, limit, ",\"description\":"));
                TRY(buf_json_str(b, limit, oa->tags[i].description));
            }
            TRY(buf_str(b, limit, "}"));
        }
        TRY(buf_str(b, limit, "]"));
    }

    collector col = {0};
    if (walk_trie(&app->root, &col) != 0) {
        free_collected(&col);
        return CP_BUF_OOM;
    }
    if (col.count > 1) qsort(col.items, col.count, sizeof(*col.items), cmp_ops);

    int rc = buf_str(b, limit, ",\"paths\":{");
    for (size_t i = 0; rc == CP_BUF_OK && i < col.count;) {
        if (i) rc = buf_str(b, limit, ",");
        if (rc == CP_BUF_OK) rc = buf_json_str(b, limit, col.items[i].path);
        if (rc == CP_BUF_OK) rc = buf_str(b, limit, ":{");
        size_t j = i;
        while (rc == CP_BUF_OK && j < col.count && !strcmp(col.items[j].path, col.items[i].path)) {
            if (j > i) rc = buf_str(b, limit, ",");
            if (rc == CP_BUF_OK) rc = buf_json_str(b, limit, method_lower(col.items[j].method));
            if (rc == CP_BUF_OK) rc = buf_str(b, limit, ":");
            if (rc == CP_BUF_OK) rc = emit_operation(b, limit, col.items[j].route);
            ++j;
        }
        if (rc == CP_BUF_OK) rc = buf_str(b, limit, "}");
        i = j;
    }
    free_collected(&col);
    if (rc != CP_BUF_OK) return rc;
    TRY(buf_str(b, limit, "}"));

    if (oa && oa->nsecurity) {
        TRY(buf_str(b, limit, ",\"components\":{\"securitySchemes\":{"));
        for (size_t i = 0; i < oa->nsecurity; ++i) {
            const oa_security *sc = &oa->security[i];
            if (i) TRY(buf_str(b, limit, ","));
            TRY(buf_json_str(b, limit, sc->name));
            TRY(buf_str(b, limit, ":{"));
            if (sc->kind == CAPI_SECURITY_HTTP_BEARER) {
                TRY(buf_str(b, limit, "\"type\":\"http\",\"scheme\":\"bearer\""));
                if (sc->bearer_format) {
                    TRY(buf_str(b, limit, ",\"bearerFormat\":"));
                    TRY(buf_json_str(b, limit, sc->bearer_format));
                }
            } else if (sc->kind == CAPI_SECURITY_HTTP_BASIC) {
                TRY(buf_str(b, limit, "\"type\":\"http\",\"scheme\":\"basic\""));
            } else {
                const char *loc = sc->kind == CAPI_SECURITY_API_KEY_HEADER ? "header" :
                                  sc->kind == CAPI_SECURITY_API_KEY_QUERY ? "query" : "cookie";
                TRY(buf_str(b, limit, "\"type\":\"apiKey\",\"in\":"));
                TRY(buf_json_str(b, limit, loc));
                TRY(buf_str(b, limit, ",\"name\":"));
                TRY(buf_json_str(b, limit, sc->param_name));
            }
            if (sc->description) {
                TRY(buf_str(b, limit, ",\"description\":"));
                TRY(buf_json_str(b, limit, sc->description));
            }
            TRY(buf_str(b, limit, "}"));
        }
        TRY(buf_str(b, limit, "}}"));
    }

    TRY(buf_str(b, limit, "}"));
    return CP_BUF_OK;
}

static int serialize_swagger_html(const cp_openapi *oa, cp_buf *b, size_t limit) {
    const char *title = oa->title ? oa->title : "capi API";
    const char *css = oa->swagger_css_url ? oa->swagger_css_url : OA_DEFAULT_CSS;
    const char *js = oa->swagger_js_url ? oa->swagger_js_url : OA_DEFAULT_JS;

    TRY(buf_str(b, limit,
        "<!DOCTYPE html>\n"
        "<html lang=\"en\">\n"
        "<head>\n"
        "<meta charset=\"utf-8\">\n"
        "<meta name=\"viewport\" content=\"width=device-width, initial-scale=1\">\n"
        "<title>"));
    TRY(buf_html_str(b, limit, title));
    TRY(buf_str(b, limit, " - Swagger UI</title>\n<link type=\"text/css\" rel=\"stylesheet\" href=\""));
    TRY(buf_html_str(b, limit, css));
    TRY(buf_str(b, limit, "\">\n"));
    if (oa->swagger_favicon_url) {
        TRY(buf_str(b, limit, "<link rel=\"shortcut icon\" href=\""));
        TRY(buf_html_str(b, limit, oa->swagger_favicon_url));
        TRY(buf_str(b, limit, "\">\n"));
    }
    TRY(buf_str(b, limit,
        "<style>html{box-sizing:border-box;overflow-y:scroll}body{margin:0;background:#fafafa}</style>\n"
        "</head>\n"
        "<body>\n"
        "<div id=\"swagger-ui\"></div>\n"
        "<script src=\""));
    TRY(buf_html_str(b, limit, js));
    TRY(buf_str(b, limit,
        "\"></script>\n"
        "<script>\n"
        "window.ui = SwaggerUIBundle({\n"
        "  url: "));
    TRY(buf_json_str_n(b, limit, oa->openapi_url, strlen(oa->openapi_url), true));
    TRY(buf_str(b, limit,
        ",\n"
        "  dom_id: '#swagger-ui',\n"
        "  layout: 'BaseLayout',\n"
        "  deepLinking: true,\n"
        "  showExtensions: true,\n"
        "  showCommonExtensions: true,\n"));
    if (oa->disable_try_it_out) {
        TRY(buf_str(b, limit, "  supportedSubmitMethods: [],\n"));
    }
    TRY(buf_str(b, limit,
        "  presets: [SwaggerUIBundle.presets.apis, SwaggerUIBundle.SwaggerUIStandalonePreset]\n"
        "});\n"
        "</script>\n"
        "</body>\n"
        "</html>\n"));
    return CP_BUF_OK;
}
#undef TRY

static void serve_openapi_json(capi_ctx *ctx) {
    const capi_app *app = capi_data(ctx);
    cp_buf buf = {0};
    int rc = serialize_openapi(app, &buf, app->limits.max_response_bytes);
    if (rc != CP_BUF_OK) {
        free(buf.data);
        if (rc == CP_BUF_LIMIT) capi_fail_with(ctx, CAPI_ERROR_RESPONSE_LIMIT, "capi_openapi");
        else cp_fail(ctx, CAPI_ERROR_OUT_OF_MEMORY, "capi_openapi", ENOMEM);
        return;
    }
    capi_set_header(ctx, "Cache-Control", "no-store");
    if (capi_json(ctx, 200, "") == 0) capi_write(ctx, buf.data, buf.len);
    free(buf.data);
}

static void serve_swagger_ui(capi_ctx *ctx) {
    const capi_app *app = capi_data(ctx);
    cp_buf buf = {0};
    int rc = serialize_swagger_html(app->openapi, &buf, app->limits.max_response_bytes);
    if (rc != CP_BUF_OK) {
        free(buf.data);
        if (rc == CP_BUF_LIMIT) capi_fail_with(ctx, CAPI_ERROR_RESPONSE_LIMIT, "capi_swagger_ui");
        else cp_fail(ctx, CAPI_ERROR_OUT_OF_MEMORY, "capi_swagger_ui", ENOMEM);
        return;
    }
    capi_set_header(ctx, "Cache-Control", "no-store");
    if (capi_html(ctx, 200, "") == 0) capi_write(ctx, buf.data, buf.len);
    free(buf.data);
}

char *capi_openapi_json(const capi_app *app, size_t *out_len) {
    if (out_len) *out_len = 0;
    if (!app) return NULL;
    cp_buf buf = {0};
    size_t limit = app->limits.max_response_bytes;
    if (limit < 1024 * 1024) limit = 1024 * 1024;
    if (serialize_openapi(app, &buf, limit) != CP_BUF_OK ||
        cp_buf_append(&buf, "", 1, limit + 1) != CP_BUF_OK) {
        free(buf.data);
        return NULL;
    }
    if (out_len) *out_len = buf.len - 1;
    return buf.data;
}

int capi_openapi_enable(capi_app *app, capi_openapi_options options) {
    if (!app || cp_app_frozen(app)) return -1;
    if (app->openapi) return cp_app_error(app, "openapi is already enabled on this app");

    const char *openapi_url = options.openapi_url ? options.openapi_url : "/openapi.json";
    const char *docs_url = options.docs_url ? options.docs_url : "/docs";
    if (*docs_url && !*openapi_url)
        return cp_app_error(app, "Swagger UI requires a non-empty openapi_url");
    if (*openapi_url && !valid_static_endpoint(openapi_url))
        return cp_app_error(app, "invalid openapi_url");
    if (*docs_url && !valid_static_endpoint(docs_url))
        return cp_app_error(app, "invalid docs_url");
    if (*openapi_url && *docs_url && !strcmp(openapi_url, docs_url))
        return cp_app_error(app, "openapi_url and docs_url must differ");

    if (!valid_utf8_opt(options.title) || !valid_utf8_opt(options.version) ||
        !valid_utf8_opt(options.description) || !valid_utf8_opt(options.terms_of_service) ||
        !valid_utf8_opt(options.contact_name) || !valid_utf8_opt(options.contact_url) ||
        !valid_utf8_opt(options.contact_email) || !valid_utf8_opt(options.license_name) ||
        !valid_utf8_opt(options.license_url) ||
        (options.license_url && !options.license_name))
        return cp_app_error(app, "invalid OpenAPI info metadata");

    if ((options.swagger_js_url && !valid_asset_url(options.swagger_js_url)) ||
        (options.swagger_css_url && !valid_asset_url(options.swagger_css_url)) ||
        (options.swagger_favicon_url && !valid_asset_url(options.swagger_favicon_url)))
        return cp_app_error(app, "invalid Swagger UI asset URL");

    if ((options.nservers && (!options.servers || options.nservers > OA_MAX_SERVERS)) ||
        (options.ntags && (!options.tags || options.ntags > OA_MAX_TAGS)) ||
        (options.nsecurity && (!options.security || options.nsecurity > OA_MAX_SECURITY)))
        return cp_app_error(app, "invalid OpenAPI servers, tags, or security list");

    cp_openapi *oa = calloc(1, sizeof(*oa));
    if (!oa) return cp_app_error(app, "out of memory");
    bool oom = false;
    oa->title = dup_opt(options.title, &oom);
    oa->version = dup_opt(options.version, &oom);
    oa->description = dup_opt(options.description, &oom);
    oa->terms_of_service = dup_opt(options.terms_of_service, &oom);
    oa->contact_name = dup_opt(options.contact_name, &oom);
    oa->contact_url = dup_opt(options.contact_url, &oom);
    oa->contact_email = dup_opt(options.contact_email, &oom);
    oa->license_name = dup_opt(options.license_name, &oom);
    oa->license_url = dup_opt(options.license_url, &oom);
    oa->openapi_url = dup_opt(openapi_url, &oom);
    oa->docs_url = dup_opt(docs_url, &oom);
    oa->swagger_js_url = dup_opt(options.swagger_js_url, &oom);
    oa->swagger_css_url = dup_opt(options.swagger_css_url, &oom);
    oa->swagger_favicon_url = dup_opt(options.swagger_favicon_url, &oom);
    oa->disable_try_it_out = options.disable_try_it_out;
    if (oom) goto fail_oom;

    if (options.nservers) {
        oa->servers = calloc(options.nservers, sizeof(*oa->servers));
        if (!oa->servers) goto fail_oom;
        oa->nservers = options.nservers;
        for (size_t i = 0; i < options.nservers; ++i) {
            if (!valid_utf8_req(options.servers[i].url) || !valid_utf8_opt(options.servers[i].description)) {
                cp_openapi_free(oa);
                return cp_app_error(app, "invalid OpenAPI server entry");
            }
            oa->servers[i].url = dup_opt(options.servers[i].url, &oom);
            oa->servers[i].description = dup_opt(options.servers[i].description, &oom);
            if (oom) goto fail_oom;
        }
    }

    if (options.ntags) {
        oa->tags = calloc(options.ntags, sizeof(*oa->tags));
        if (!oa->tags) goto fail_oom;
        oa->ntags = options.ntags;
        for (size_t i = 0; i < options.ntags; ++i) {
            if (!valid_utf8_req(options.tags[i].name) || !valid_utf8_opt(options.tags[i].description)) {
                cp_openapi_free(oa);
                return cp_app_error(app, "invalid OpenAPI tag entry");
            }
            oa->tags[i].name = dup_opt(options.tags[i].name, &oom);
            oa->tags[i].description = dup_opt(options.tags[i].description, &oom);
            if (oom) goto fail_oom;
        }
    }

    if (options.nsecurity) {
        oa->security = calloc(options.nsecurity, sizeof(*oa->security));
        if (!oa->security) goto fail_oom;
        oa->nsecurity = options.nsecurity;
        for (size_t i = 0; i < options.nsecurity; ++i) {
            const capi_openapi_security *sc = &options.security[i];
            bool api_key = sc->kind == CAPI_SECURITY_API_KEY_HEADER ||
                           sc->kind == CAPI_SECURITY_API_KEY_QUERY ||
                           sc->kind == CAPI_SECURITY_API_KEY_COOKIE;
            if (!valid_utf8_req(sc->name) ||
                sc->kind < CAPI_SECURITY_HTTP_BEARER || sc->kind > CAPI_SECURITY_API_KEY_COOKIE ||
                (api_key && !valid_utf8_req(sc->param_name)) ||
                !valid_utf8_opt(sc->bearer_format) || !valid_utf8_opt(sc->description)) {
                cp_openapi_free(oa);
                return cp_app_error(app, "invalid OpenAPI security scheme");
            }
            oa->security[i].name = dup_opt(sc->name, &oom);
            oa->security[i].kind = sc->kind;
            oa->security[i].param_name = dup_opt(sc->param_name, &oom);
            oa->security[i].bearer_format = dup_opt(sc->bearer_format, &oom);
            oa->security[i].description = dup_opt(sc->description, &oom);
            if (oom) goto fail_oom;
        }
    }

    /* Mount endpoints atomically via a temporary router so conflicts/OOM leave app unchanged. */
    if (*openapi_url || *docs_url) {
        capi_router *docs = capi_router_new();
        if (!docs) goto fail_oom;
        capi_openapi_op hidden = {.exclude = true};
        int rrc = 0;
        if (*openapi_url)
            rrc = capi_router_route_doc(docs, CAPI_GET, openapi_url, serve_openapi_json, app, &hidden);
        if (!rrc && *docs_url)
            rrc = capi_router_route_doc(docs, CAPI_GET, docs_url, serve_swagger_ui, app, &hidden);
        if (rrc) {
            cp_app_error(app, capi_router_error(docs));
            capi_router_free(docs);
            cp_openapi_free(oa);
            return -1;
        }
        int irc = capi_include_router(app, "", docs);
        capi_router_free(docs);
        if (irc) {
            cp_openapi_free(oa);
            return -1;
        }
    }

    app->openapi = oa;
    return 0;
fail_oom:
    cp_openapi_free(oa);
    return cp_app_error(app, "out of memory");
}
