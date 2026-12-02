# Compiled HTML Templates

`capi::templates` is an optional, dependency-free C11 HTML template engine with a Mustache-inspired syntax and typed C data structures. Templates compile once at startup into immutable bytecode operations; rendering performs zero filesystem access and zero template parsing.

- **Header:** [`include/capi_template.h`](../include/capi_template.h)
- **CMake option:** `-DCAPI_WITH_TEMPLATES=ON` (enabled by default; disable with `-DCAPI_WITH_TEMPLATES=OFF`)
- **CMake target:** `capi::templates` (links `capi::capi` publicly)
- **pkg-config:** `capi-templates`
- **Complete examples:** [Todo Web App](../examples/todo/README.md) and [Fieldnotes](../examples/notes/README.md)

---

## Build & Link

In an installed consumer project:

```cmake
find_package(capi 0.5 CONFIG REQUIRED COMPONENTS templates)
target_link_libraries(my_app PRIVATE capi::templates)
```

---

## Complete API Reference

```c
typedef struct capi_template capi_template;
typedef struct {
    size_t offset;     /* byte offset in source */
    size_t line;       /* 1-based line number */
    size_t column;     /* 1-based byte column within line */
    char message[160]; /* human-readable diagnostic */
} capi_template_error;

CAPI_NODISCARD capi_template *capi_template_compile(const char *source, size_t len,
                                                    capi_template_error *error);
CAPI_NODISCARD capi_template *capi_template_load(const char *path,
                                                 capi_template_error *error);
void capi_template_free(capi_template *view);

typedef enum {
    CAPI_VALUE_NULL, CAPI_VALUE_STRING, CAPI_VALUE_BOOL,
    CAPI_VALUE_INT, CAPI_VALUE_OBJECT, CAPI_VALUE_LIST
} capi_value_type;

typedef struct capi_value capi_value;
typedef struct capi_field capi_field;
struct capi_value {
    capi_value_type type;
    union {
        capi_str string;
        bool boolean;
        int64_t integer;
        struct { const capi_field *fields; size_t len; } object;
        struct { const capi_value *items; size_t len; } list;
    } as;
};
struct capi_field { const char *name; capi_value value; };

capi_value capi_value_text(const char *text);
capi_value capi_value_string(capi_str string);
capi_value capi_value_bool(bool boolean);
capi_value capi_value_int(int64_t integer);
capi_value capi_value_object(const capi_field *fields, size_t len);
capi_value capi_value_list(const capi_value *items, size_t len);

#define CAPI_OBJECT_FROM(fields) capi_value_object((fields), sizeof(fields) / sizeof((fields)[0]))
#define CAPI_LIST_FROM(items)    capi_value_list((items), sizeof(items) / sizeof((items)[0]))

typedef struct { const char *name; const capi_template *view; } capi_partial;

int capi_render(capi_ctx *ctx, int status, const capi_template *view, const capi_value *data);
int capi_render_with(capi_ctx *ctx, int status, const capi_template *view, const capi_value *data,
                     const capi_partial *partials, size_t count);
```

---

## Compiling, Loading & Freeing Templates

- **`capi_template_load(path, &error)`:** Opens `path` in binary mode, sizes regular files via `fstat` (avoiding unnecessary 1 MiB startup allocations for small files; streams/pipes grow from 4 KiB), stops reading beyond 1 MiB + 1 byte, and compiles the source.
- **`capi_template_compile(source, len, &error)`:** Copies `source` bytes and compiles them into an immutable `capi_template`. Passing `(NULL, 0)` compiles an empty template. `error` may be `NULL`.
- **`capi_template_error`:** Zeroed at the start of every call. On syntax failure, reports `offset`, 1-based `line`, and 1-based byte `column`. Pre-parse or file I/O errors report `offset = 0, line = 1, column = 1` with the `strerror_r` / diagnostic message.
- **Immutability & sharing:** Compiled templates are strictly read-only and may be shared across requests and server threads. Free them with `capi_template_free` (NULL-safe) after all servers stop.

### Example: Loading From Disk and Compiling In-Memory

```c
capi_template_error err;

/* Load from file: */
capi_template *page = capi_template_load("views/index.html", &err);
if (!page) {
    fprintf(stderr, "views/index.html:%zu:%zu (offset %zu): %s\n",
            err.line, err.column, err.offset, err.message);
    return 1;
}

/* Compile from string literal: */
const char badge_src[] = "<span class=\"badge\">{{label}} ({{count}})</span>";
capi_template *badge = capi_template_compile(badge_src, sizeof(badge_src) - 1, &err);
if (!badge) {
    fprintf(stderr, "badge:%zu:%zu: %s\n", err.line, err.column, err.message);
    capi_template_free(page);
    return 1;
}
```

---

## Data Constructors & Macros

All `capi_value_*` constructors **borrow** their pointers without allocating or copying. Keep all strings, `capi_field` arrays, and `capi_value` arrays alive until `capi_render` / `capi_render_with` returns.

- `capi_value_text(cstr)`: wraps a NUL-terminated string (`strlen`). Note: `capi_value_text(NULL)` creates an empty `CAPI_VALUE_STRING` `{NULL, 0}`, not `CAPI_VALUE_NULL`.
- `capi_value_string(s)`: wraps an explicit-length `capi_str` (ideal for arena-copied SQLite columns or request views).
- `capi_value_bool(b)` / `capi_value_int(n)`: boolean (`true`/`false`) and 64-bit signed decimal integer.
- `capi_value_object(fields, len)` / `CAPI_OBJECT_FROM(fields)`: object from a `capi_field` array.
- `capi_value_list(items, len)` / `CAPI_LIST_FROM(items)`: list from a `capi_value` array.
- **Null value:** Zero-initialize `(capi_value){0}` (`type == CAPI_VALUE_NULL`).

### Example: `CAPI_OBJECT_FROM` and `CAPI_LIST_FROM`

```c
static void render_dashboard(capi_ctx *ctx) {
    const capi_template *tpl = capi_data(ctx);

    capi_field author_fields[] = {
        {"name", capi_value_text("Ada Lovelace")},
        {"role", capi_value_text("Lead Engineer")},
    };
    capi_value tags[] = {
        capi_value_text("c11"),
        capi_value_text("http"),
        capi_value_text("templates"),
    };
    capi_field root_fields[] = {
        {"title", capi_value_text("Status <OK> & Ready")},
        {"author", CAPI_OBJECT_FROM(author_fields)},
        {"tags", CAPI_LIST_FROM(tags)},
        {"count", capi_value_int(0)},
        {"maintenance", capi_value_bool(false)},
        {"notice", (capi_value){0}}, /* CAPI_VALUE_NULL */
    };
    capi_value model = CAPI_OBJECT_FROM(root_fields);

    capi_render(ctx, 200, tpl, &model);
}
```

---

## Template Syntax Reference & Examples

| Syntax | Meaning | Example Input | Rendered Output |
| --- | --- | --- | --- |
| `{{name}}` | HTML-escaped value | `name = "<b>A & B</b>"` | `&lt;b&gt;A &amp; B&lt;/b&gt;` |
| `{{{raw}}}` | Trusted raw output (no escaping) | `raw = "<em>OK</em>"` | `<em>OK</em>` |
| `{{a.b}}` | Dotted object lookup | `author.name = "Ada"` | `Ada` |
| `{{.}}` | Current section/list item | inside `{{#tags}}` | `c11`, `http`, `templates` |
| `{{#sec}}...{{/sec}}` | Truthy section or list loop | `tags = ["a", "b"]` | repeats body for `"a"`, `"b"` |
| `{{^sec}}...{{/sec}}` | Inverted section (when falsy/missing) | `tags = []` | renders fallback HTML |
| `{{! comment }}` | Comment (omitted at compile time) | `{{! TODO }}` | *(empty)* |
| `{{>name}}` | Render registered compiled partial | `partials = {{"card", card}}` | renders `card` in current scope |

### Complete Syntax Rules

1. **Tag names:** ASCII `[A-Za-z0-9_.-]+` with no leading `.`, trailing `.`, or `..` — or the exact single dot `.`.
2. **Whitespace:**
   - Inside tags (`{{ name }}`, `{{# items }}`, `{{> card }}`), ASCII spaces, tabs, CR, and LF around the tag name and after `#`/`^`/`/`/`>` are trimmed.
   - Outside tags, **all whitespace is preserved literally** (including standalone tag lines and indentation around partials).
3. **Lookup & shadowing:**
   - First path segment searches the current frame, then walks parent frames (first matching field in an object wins).
   - Subsequent dotted segments (`a.b.c`) resolve strictly inside the resolved object with no parent fallback.
   - A present `CAPI_VALUE_NULL` field **shadows** an outer field with the same name.
   - Missing values interpolate as empty text.
4. **Truthiness:**
   - **Falsy:** missing, `CAPI_VALUE_NULL`, `CAPI_VALUE_BOOL(false)`, empty string (`len == 0`), empty list (`len == 0`).
   - **Truthy:** `CAPI_VALUE_BOOL(true)`, non-empty string, non-empty list, **all integers (including `0`)**, and **all objects (including empty objects)**.
5. **Section context:**
   - A list enters each item in order as the new current frame (parent lookup still reaches outer fields).
   - An object, string, integer, or `bool(true)` enters that value as the current frame (so `{{.}}` inside `{{#flag}}...{{/flag}}` renders `"true"`).
6. **Direct interpolation:** Strings emit bytes (escaped or raw), ints emit signed decimal, booleans emit `true`/`false`, and `NULL`/objects/lists emit nothing.
7. **Not full Mustache:** No `{{&name}}`, no `{{=...=}}` delimiter changes, no lambdas, no expressions/helpers, no automatic layouts, and no runtime file includes.

### Example: Partials, Dotted Lookup, Loops, Inverted Sections & Comments

Template `views/board.html`:

```html
<!doctype html>
<html>
<head><title>{{title}}</title></head>
<body>
  {{! Rendered using compiled partials and escaped interpolation }}
  <h1>{{title}}</h1>
  <p>Owner: {{author.name}} ({{author.role}})</p>

  <ul>
  {{#tags}}<li>{{.}}</li>{{/tags}}
  </ul>

  {{#tasks}}
    {{>task_card}}
  {{/tasks}}
  {{^tasks}}
    <p>No tasks remaining.</p>
  {{/tasks}}
</body>
</html>
```

Partial `views/task_card.html`:

```html
<article class="card {{#done}}done{{/done}}">
  <h2>{{name}}</h2>
  <p>Assigned under: {{author.name}}</p>
</article>
```

Rendering with `capi_render_with`:

```c
typedef struct {
    const capi_template *board;
    const capi_template *task_card;
} view_set;

static void show_board(capi_ctx *ctx) {
    const view_set *views = capi_data(ctx);

    capi_field t1[] = {
        {"name", capi_value_text("Ship 0.5 docs")},
        {"done", capi_value_bool(true)},
    };
    capi_field t2[] = {
        {"name", capi_value_text("Review <edge> cases")},
        {"done", capi_value_bool(false)},
    };
    capi_value tasks[] = { CAPI_OBJECT_FROM(t1), CAPI_OBJECT_FROM(t2) };
    capi_field author[] = {
        {"name", capi_value_text("Ada")},
        {"role", capi_value_text("Maintainer")},
    };
    capi_field root[] = {
        {"title", capi_value_text("Release Board")},
        {"author", CAPI_OBJECT_FROM(author)},
        {"tasks", CAPI_LIST_FROM(tasks)},
    };
    capi_value model = CAPI_OBJECT_FROM(root);
    capi_partial partials[] = {
        {"task_card", views->task_card},
    };

    capi_render_with(ctx, 200, views->board, &model, partials, 1);
}
```

---

## Dynamic Lists From SQLite Rows in the Request Arena

When rendering a dynamic number of rows from SQLite, allocate the `capi_value` list and per-row `capi_field` arrays in the request arena (`capi_alloc`) and copy text columns with `capi_sqlite_copy_text`:

```c
static void list_notes_html(capi_ctx *ctx) {
    app_state *st = capi_data(ctx);
    sqlite3_stmt *stmt = NULL;
    if (capi_sqlite_prepare(ctx, st->db,
            "SELECT id, title FROM notes ORDER BY id DESC LIMIT 100", &stmt) != SQLITE_OK) {
        capi_fail_with(ctx, CAPI_ERROR_DATABASE, "list_notes");
        return;
    }

    capi_value *items = capi_alloc(ctx, 100 * sizeof(*items));
    capi_field (*rows)[2] = capi_alloc(ctx, 100 * sizeof(*rows));
    if (!items || !rows) return; /* arena limit already recorded */

    size_t count = 0;
    int rc;
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW && count < 100) {
        capi_str title;
        if (capi_sqlite_copy_text(ctx, stmt, 1, &title) != SQLITE_OK) return;
        rows[count][0] = (capi_field){"id", capi_value_int(sqlite3_column_int64(stmt, 0))};
        rows[count][1] = (capi_field){"title", capi_value_string(title)};
        items[count] = capi_value_object(rows[count], 2);
        count++;
    }
    if (rc != SQLITE_DONE && rc != SQLITE_ROW) {
        capi_fail_with(ctx, CAPI_ERROR_DATABASE, "step_notes");
        return;
    }

    capi_field root[] = {
        {"notes", capi_value_list(items, count)},
    };
    capi_value model = CAPI_OBJECT_FROM(root);
    capi_render(ctx, 200, st->notes_view, &model);
}
```

---

## Escaping, Limits & Error Handling

### Escaping Boundaries
`{{name}}` escapes exactly five HTML characters: `&` → `&amp;`, `<` → `&lt;`, `>` → `&gt;`, `"` → `&quot;`, `'` → `&#39;`.
- Safe for **HTML element text** and **quoted HTML attributes** (`value="{{name}}"`).
- **Not** safe for `<script>`, `<style>`, unquoted attributes, or unvalidated `href`/`src` URLs (always validate URL schemes like `https://` or `/` separately).
- Only use `{{{raw}}}` for HTML you explicitly trust.

### Hard Limits

| Limit | Value | When Enforced |
| --- | --- | --- |
| Source size | `1 MiB` (`1,048,576` B) | `capi_template_compile` / `capi_template_load` |
| Compiled operations | `65,536` ops | `capi_template_compile` |
| Nesting depth (sections + partials) | `64` levels | Compile-time (sections) and render-time (sections + partials) |
| Render step budget | `1,000,000` steps | Render-time (1 step per executed op + 1 per list item, even for empty bodies) |
| Response output size | `limits.max_response_bytes` | Render-time via `capi_write` / `capi_printf` |

### Render Behavior & Error Codes
- `capi_render` / `capi_render_with` call `capi_html(ctx, status, "")`, setting status and `Content-Type: text/html; charset=utf-8`, clearing any existing body, and preserving other headers.
- Invalid arguments (`!view`, `!data`, or `count > 0 && !partials`) record `CAPI_ERROR_ARGUMENT` (`"capi_render"`).
- Missing referenced partial, `partial.view == NULL`, depth > 64, render budget exhausted, invalid `capi_value_type`, `list{NULL, >0}`, or escaped `string{NULL, >0}` record `CAPI_ERROR_TEMPLATE` (`"capi_render"`).
- Writer failures (e.g. `CAPI_ERROR_RESPONSE_LIMIT`, `CAPI_ERROR_OUT_OF_MEMORY`, or `CAPI_ERROR_ARGUMENT` on raw `string{NULL, >0}`) keep their first-error-wins code.
- Any render failure returns `-1` and substitutes a clean `500 Internal Server Error` on finalization.
