#ifndef CAPI_OPENAPI_H
#define CAPI_OPENAPI_H

/* Automatic OpenAPI 3.1.0 schema generation and interactive Swagger UI.
 * Built into the dependency-free core library (capi::capi).
 * All strings and arrays passed to setup functions are deep-copied. */
#include "capi.h"

#ifdef __cplusplus
extern "C" {
#endif

#define CAPI_OPENAPI_COUNT(array) (sizeof(array) / sizeof((array)[0]))

typedef enum {
    CAPI_PARAM_PATH,
    CAPI_PARAM_QUERY,
    CAPI_PARAM_HEADER,
    CAPI_PARAM_COOKIE
} capi_param_in;

typedef enum {
    CAPI_SCHEMA_STRING,
    CAPI_SCHEMA_INTEGER,
    CAPI_SCHEMA_NUMBER,
    CAPI_SCHEMA_BOOLEAN,
    CAPI_SCHEMA_ARRAY,
    CAPI_SCHEMA_OBJECT
} capi_schema_type;

typedef struct {
    const char *name;
    capi_param_in in;
    capi_schema_type type;   /* default 0: CAPI_SCHEMA_STRING */
    const char *description; /* optional */
    const char *format;      /* optional, e.g. "int64", "uuid" */
    const char *example;     /* optional example string */
    bool required;           /* always emitted true for CAPI_PARAM_PATH */
    bool has_minimum;
    int64_t minimum;
    bool has_maximum;
    int64_t maximum;
    size_t min_length;
    size_t max_length;
} capi_openapi_param;

typedef struct {
    const char *name;
    capi_schema_type type;   /* default 0: CAPI_SCHEMA_STRING */
    const char *description; /* optional */
    const char *format;      /* optional */
    const char *example;     /* optional example string */
    bool required;
    size_t min_length;
    size_t max_length;
} capi_openapi_field;

typedef struct {
    const char *description;  /* optional */
    const char *content_type; /* NULL: "application/json" */
    const capi_openapi_field *fields;
    size_t nfields;
    const char *schema_json;  /* optional valid JSON Schema object; overrides fields */
    const char *example_json; /* optional valid JSON example value */
    bool required;
} capi_openapi_body;

typedef struct {
    int status;               /* HTTP status code (100-599) */
    const char *description;  /* NULL: standard HTTP reason phrase */
    const char *content_type; /* NULL: omitted for 204/304, else "application/json" if schema set */
    const capi_openapi_field *fields;
    size_t nfields;
    bool is_array;            /* true wraps fields object in {"type":"array","items":...} */
    const char *schema_json;  /* optional valid JSON Schema object; overrides fields */
    const char *example_json; /* optional valid JSON example value */
} capi_openapi_response;

typedef struct {
    const char *summary;
    const char *description;
    const char *operation_id;
    const char *const *tags;
    size_t ntags;
    const capi_openapi_param *params;
    size_t nparams;
    const capi_openapi_body *request_body;
    const capi_openapi_response *responses;
    size_t nresponses;
    const char *security_scheme; /* optional key in components.securitySchemes */
    bool deprecated;
    bool exclude; /* true hides route from generated OpenAPI document */
} capi_openapi_op;

typedef struct {
    const char *name;
    const char *description;
} capi_openapi_tag;

typedef struct {
    const char *url;
    const char *description;
} capi_openapi_server;

typedef enum {
    CAPI_SECURITY_HTTP_BEARER,
    CAPI_SECURITY_HTTP_BASIC,
    CAPI_SECURITY_API_KEY_HEADER,
    CAPI_SECURITY_API_KEY_QUERY,
    CAPI_SECURITY_API_KEY_COOKIE
} capi_security_kind;

typedef struct {
    const char *name;          /* scheme key, e.g. "bearerAuth" */
    capi_security_kind kind;
    const char *param_name;    /* required for API_KEY_* (e.g. "X-API-Key") */
    const char *bearer_format; /* optional for HTTP_BEARER (e.g. "JWT") */
    const char *description;   /* optional */
} capi_openapi_security;

typedef struct {
    const char *title;               /* NULL: "capi API" */
    const char *version;             /* NULL: CAPI_VERSION */
    const char *description;         /* optional Markdown description */
    const char *terms_of_service;    /* optional URL */
    const char *contact_name;        /* optional */
    const char *contact_url;         /* optional */
    const char *contact_email;       /* optional */
    const char *license_name;        /* optional */
    const char *license_url;         /* optional */
    const capi_openapi_server *servers;
    size_t nservers;
    const capi_openapi_tag *tags;
    size_t ntags;
    const capi_openapi_security *security;
    size_t nsecurity;
    const char *openapi_url;         /* NULL: "/openapi.json"; "" disables endpoint */
    const char *docs_url;            /* NULL: "/docs"; "" disables Swagger UI */
    const char *swagger_js_url;      /* NULL: Swagger UI 5 bundle CDN */
    const char *swagger_css_url;     /* NULL: Swagger UI 5 CSS CDN */
    const char *swagger_favicon_url; /* optional favicon URL */
    bool disable_try_it_out;         /* true disables Swagger UI "Try it out" */
} capi_openapi_options;

/* Deep-copy options into app and mount the OpenAPI JSON and Swagger UI routes
 * (both excluded from the schema). Routes added before or after this call are
 * discovered automatically. Respects live-app freeze. Returns 0 or -1. */
CAPI_NODISCARD int capi_openapi_enable(capi_app *app, capi_openapi_options options);

/* Register a route with deep-copied OpenAPI operation metadata. */
CAPI_NODISCARD int capi_route_doc(capi_app *app, capi_method method, const char *path,
                                  capi_handler handler, void *data,
                                  const capi_openapi_op *doc);

/* Register a route on a reusable router with deep-copied OpenAPI metadata. */
CAPI_NODISCARD int capi_router_route_doc(capi_router *router, capi_method method,
                                         const char *path, capi_handler handler,
                                         void *data, const capi_openapi_op *doc);

/* Attach a default OpenAPI tag to all routes in a router (up to 16 tags). */
CAPI_NODISCARD int capi_router_tag(capi_router *router, const char *tag);

/* Attach a default OpenAPI security scheme name to all routes in a router. */
CAPI_NODISCARD int capi_router_security(capi_router *router, const char *scheme);

/* Generate the OpenAPI 3.1.0 JSON document as a heap-allocated NUL-terminated
 * string. Caller frees with free(). Works with or without capi_openapi_enable. */
CAPI_NODISCARD char *capi_openapi_json(const capi_app *app, size_t *out_len);

#ifdef __cplusplus
}
#endif
#endif
