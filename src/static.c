#define _POSIX_C_SOURCE 200809L
#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#endif
#include "internal.h"
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

typedef struct {
    int root_fd;
    char *index_file;
    char *cache_control;
    bool allow_dotfiles;
    bool disable_ranges;
} static_mount;

static void free_static(void *ptr) {
    static_mount *m = ptr;
    if (!m) return;
    if (m->root_fd >= 0) close(m->root_fd);
    free(m->index_file);
    free(m->cache_control);
    free(m);
}

static const char *mime_for_name(const char *name, size_t len) {
    static const struct { const char *ext; const char *mime; } table[] = {
        {".html", "text/html; charset=utf-8"},
        {".htm", "text/html; charset=utf-8"},
        {".css", "text/css; charset=utf-8"},
        {".js", "application/javascript; charset=utf-8"},
        {".mjs", "application/javascript; charset=utf-8"},
        {".json", "application/json; charset=utf-8"},
        {".svg", "image/svg+xml"},
        {".png", "image/png"},
        {".jpg", "image/jpeg"},
        {".jpeg", "image/jpeg"},
        {".gif", "image/gif"},
        {".webp", "image/webp"},
        {".ico", "image/x-icon"},
        {".txt", "text/plain; charset=utf-8"},
        {".xml", "application/xml; charset=utf-8"},
        {".wasm", "application/wasm"},
        {".woff", "font/woff"},
        {".woff2", "font/woff2"},
        {".pdf", "application/pdf"},
        {".map", "application/json; charset=utf-8"},
    };
    const char *dot = NULL;
    for (size_t i = len; i > 0; --i) {
        if (name[i - 1] == '/') break;
        if (name[i - 1] == '.') { dot = name + i - 1; break; }
    }
    if (!dot) return "application/octet-stream";
    capi_str ext = {dot, (size_t)((name + len) - dot)};
    for (size_t i = 0; i < sizeof(table) / sizeof(table[0]); ++i) {
        if (capi_str_caseeq(ext, table[i].ext)) return table[i].mime;
    }
    return "application/octet-stream";
}

static bool format_http_time(time_t t, char out[40]) {
    struct tm utc;
    static const char *days[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
    static const char *months[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    if (!gmtime_r(&t, &utc)) return false;
    int n = snprintf(out, 40, "%s, %02d %s %04d %02d:%02d:%02d GMT",
                     days[utc.tm_wday], utc.tm_mday, months[utc.tm_mon],
                     utc.tm_year + 1900, utc.tm_hour, utc.tm_min, utc.tm_sec);
    return n > 0 && (size_t)n < 40;
}

static bool etag_matches(capi_str header, const char *etag) {
    size_t etag_len = strlen(etag);
    const char *strong = etag_len > 2 && etag[0] == 'W' && etag[1] == '/' ? etag + 2 : etag;
    size_t strong_len = strlen(strong);
    size_t at = 0;
    while (at < header.len) {
        while (at < header.len && (header.data[at] == ' ' || header.data[at] == '\t' || header.data[at] == ',')) ++at;
        size_t start = at;
        while (at < header.len && header.data[at] != ',') ++at;
        size_t stop = at;
        while (stop > start && (header.data[stop - 1] == ' ' || header.data[stop - 1] == '\t')) --stop;
        capi_str tok = {header.data + start, stop - start};
        if (capi_str_eq(tok, "*")) return true;
        if (tok.len > 2 && tok.data[0] == 'W' && tok.data[1] == '/') {
            tok.data += 2; tok.len -= 2;
        }
        if (tok.len == strong_len && memcmp(tok.data, strong, strong_len) == 0) return true;
    }
    return false;
}

/* Parse single RFC 9110 byte-range: bytes=start-end | bytes=start- | bytes=-suffix.
 * Returns 1 valid, 0 ignore (not bytes= or multi-range), -1 unsatisfiable (416). */
static int parse_range(capi_str hdr, uint64_t total, uint64_t *out_start, uint64_t *out_end) {
    if (hdr.len <= 6 || !cp_caseeq_n((capi_str){hdr.data, 6}, "bytes=", 6)) return 0;
    capi_str spec = {hdr.data + 6, hdr.len - 6};
    if (memchr(spec.data, ',', spec.len)) return 0; /* ignore multi-range per RFC */
    const char *dash = memchr(spec.data, '-', spec.len);
    if (!dash) return 0;
    capi_str left = {spec.data, (size_t)(dash - spec.data)};
    capi_str right = {dash + 1, (size_t)((spec.data + spec.len) - (dash + 1))};
    if (!left.len && !right.len) return 0;
    if (!total) return -1;
    if (!left.len) {
        uint64_t suffix = 0;
        if (capi_str_u64(right, 0, UINT64_MAX, &suffix) != CAPI_INPUT_FOUND) return 0;
        if (suffix == 0) return -1;
        *out_start = suffix >= total ? 0 : total - suffix;
        *out_end = total - 1;
        return 1;
    }
    uint64_t start = 0;
    if (capi_str_u64(left, 0, UINT64_MAX, &start) != CAPI_INPUT_FOUND) return 0;
    if (start >= total) return -1;
    uint64_t end = total - 1;
    if (right.len) {
        if (capi_str_u64(right, 0, UINT64_MAX, &end) != CAPI_INPUT_FOUND) return 0;
        if (end < start) return -1;
        if (end >= total) end = total - 1;
    }
    *out_start = start;
    *out_end = end;
    return 1;
}

static int serve_fd(capi_ctx *ctx, int fd, const char *name, size_t name_len,
                    const char *cache_control, bool enable_ranges) {
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0) return -1;
    uint64_t total = (uint64_t)st.st_size;

    char etag[64];
    snprintf(etag, sizeof(etag), "W/\"%" PRIx64 "-%" PRIx64 "\"", (uint64_t)st.st_mtime, total);
    char last_mod[40] = "";
    bool has_lm = format_http_time(st.st_mtime, last_mod);

    capi_set_header(ctx, "ETag", etag);
    if (has_lm) capi_set_header(ctx, "Last-Modified", last_mod);
    if (cache_control) capi_set_header(ctx, "Cache-Control", cache_control);
    if (enable_ranges) capi_set_header(ctx, "Accept-Ranges", "bytes");

    /* Conditional GET / HEAD -> 304 Not Modified */
    capi_str inm = capi_header(ctx, "If-None-Match");
    capi_str ims = capi_header(ctx, "If-Modified-Since");
    if ((inm.len && etag_matches(inm, etag)) ||
        (!inm.len && has_lm && ims.len && capi_str_eq(ims, last_mod))) {
        capi_status(ctx, 304);
        return 0;
    }

    uint64_t start = 0, end = total ? total - 1 : 0;
    int status = 200;
    if (enable_ranges) {
        capi_str range_hdr = capi_header(ctx, "Range");
        if (range_hdr.len) {
            int rrc = parse_range(range_hdr, total, &start, &end);
            if (rrc < 0) {
                char cr[64];
                snprintf(cr, sizeof(cr), "bytes */%" PRIu64, total);
                capi_set_header(ctx, "Content-Range", cr);
                capi_text(ctx, 416, "Range Not Satisfiable\n");
                return 0;
            }
            if (rrc > 0) {
                char cr[96];
                snprintf(cr, sizeof(cr), "bytes %" PRIu64 "-%" PRIu64 "/%" PRIu64, start, end, total);
                capi_set_header(ctx, "Content-Range", cr);
                status = 206;
            }
        }
    }

    uint64_t to_read = total ? (end - start + 1) : 0;
    if (to_read > ctx->app->limits.max_response_bytes) {
        capi_fail_with(ctx, CAPI_ERROR_RESPONSE_LIMIT, "capi_send_file");
        return -1;
    }

    capi_status(ctx, status);
    capi_set_header(ctx, "Content-Type", mime_for_name(name, name_len));
    ctx->output->len = 0;

    char chunk[16384];
    uint64_t offset = start;
    uint64_t remaining = to_read;
    while (remaining > 0) {
        size_t want = remaining < sizeof(chunk) ? (size_t)remaining : sizeof(chunk);
        ssize_t got = pread(fd, chunk, want, (off_t)offset);
        if (got < 0) {
            if (errno == EINTR) continue;
            cp_fail(ctx, CAPI_ERROR_IO, "capi_send_file", errno);
            return -1;
        }
        if (got == 0) {
            cp_fail(ctx, CAPI_ERROR_IO, "capi_send_file", EIO);
            return -1;
        }
        if (capi_write(ctx, chunk, (size_t)got)) return -1;
        offset += (uint64_t)got;
        remaining -= (uint64_t)got;
    }
    return 0;
}

int capi_send_file(capi_ctx *ctx, const char *path) {
    if (!ctx || !path || !*path) {
        if (ctx) cp_fail(ctx, CAPI_ERROR_ARGUMENT, "capi_send_file", 0);
        return -1;
    }
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        cp_fail(ctx, CAPI_ERROR_IO, "capi_send_file", errno);
        return -1;
    }
    int rc = serve_fd(ctx, fd, path, strlen(path), NULL, true);
    close(fd);
    return rc;
}

static bool valid_segment(const char *seg, size_t len, bool allow_dotfiles) {
    if (!len || len > 255) return false;
    if ((len == 1 && seg[0] == '.') || (len == 2 && seg[0] == '.' && seg[1] == '.')) return false;
    if (!allow_dotfiles && seg[0] == '.') return false;
    for (size_t i = 0; i < len; ++i) {
        if (seg[i] == '\0' || seg[i] == '/' || seg[i] == '\\') return false;
    }
    return true;
}

static void static_handler(capi_ctx *ctx) {
    const static_mount *m = capi_data(ctx);
    capi_str rel = {NULL, 0};
    capi_input_result r = capi_param_decoded(ctx, "path", &rel);
    if (r == CAPI_INPUT_NO_MEMORY) return;
    if (r == CAPI_INPUT_ENCODING) { capi_text(ctx, 400, "Invalid path encoding\n"); return; }

    /* Empty path -> serve index_file if configured, else 404. */
    if (r == CAPI_INPUT_MISSING || rel.len == 0) {
        if (!m->index_file) { capi_text(ctx, 404, "Not Found\n"); return; }
        int fd = openat(m->root_fd, m->index_file, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0) { capi_text(ctx, 404, "Not Found\n"); return; }
        if (serve_fd(ctx, fd, m->index_file, strlen(m->index_file), m->cache_control, !m->disable_ranges) < 0 &&
            !ctx->failed) {
            capi_text(ctx, 404, "Not Found\n");
        }
        close(fd);
        return;
    }

    for (size_t i = 0; i < rel.len; ++i) {
        if (rel.data[i] == '\0' || rel.data[i] == '\\') {
            capi_text(ctx, 404, "Not Found\n");
            return;
        }
    }

    /* Walk segment-by-segment with openat + O_NOFOLLOW to prevent traversal & symlink escape. */
    int dir_fd = m->root_fd;
    bool owns_dir = false;
    size_t pos = 0;
    const char *last_seg = NULL;
    size_t last_len = 0;

    while (pos < rel.len) {
        size_t end = pos;
        while (end < rel.len && rel.data[end] != '/') ++end;
        bool has_more = end < rel.len;
        size_t slen = end - pos;
        /* Trailing slash (empty final segment): open index_file inside current dir if configured. */
        if (slen == 0) {
            if (!has_more && m->index_file) {
                int fd = openat(dir_fd, m->index_file, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
                if (owns_dir) close(dir_fd);
                if (fd < 0) { capi_text(ctx, 404, "Not Found\n"); return; }
                if (serve_fd(ctx, fd, m->index_file, strlen(m->index_file), m->cache_control, !m->disable_ranges) < 0 &&
                    !ctx->failed) {
                    capi_text(ctx, 404, "Not Found\n");
                }
                close(fd);
                return;
            }
            if (owns_dir) close(dir_fd);
            capi_text(ctx, 404, "Not Found\n");
            return;
        }
        if (!valid_segment(rel.data + pos, slen, m->allow_dotfiles)) {
            if (owns_dir) close(dir_fd);
            capi_text(ctx, 404, "Not Found\n");
            return;
        }
        char seg[256];
        memcpy(seg, rel.data + pos, slen);
        seg[slen] = '\0';
        last_seg = rel.data + pos;
        last_len = slen;

        int flags = O_RDONLY | O_NOFOLLOW | O_CLOEXEC | (has_more ? O_DIRECTORY : 0);
        int next_fd = openat(dir_fd, seg, flags);
        if (owns_dir) close(dir_fd);
        if (next_fd < 0) {
            capi_text(ctx, 404, "Not Found\n");
            return;
        }
        dir_fd = next_fd;
        owns_dir = true;
        pos = has_more ? end + 1 : end;
    }

    struct stat st;
    if (fstat(dir_fd, &st) == 0 && S_ISDIR(st.st_mode)) {
        if (!m->index_file) {
            if (owns_dir) close(dir_fd);
            capi_text(ctx, 404, "Not Found\n");
            return;
        }
        int idx_fd = openat(dir_fd, m->index_file, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        if (owns_dir) close(dir_fd);
        if (idx_fd < 0) { capi_text(ctx, 404, "Not Found\n"); return; }
        if (serve_fd(ctx, idx_fd, m->index_file, strlen(m->index_file), m->cache_control, !m->disable_ranges) < 0 &&
            !ctx->failed) {
            capi_text(ctx, 404, "Not Found\n");
        }
        close(idx_fd);
        return;
    }

    if (serve_fd(ctx, dir_fd, last_seg ? last_seg : "", last_len, m->cache_control, !m->disable_ranges) < 0 &&
        !ctx->failed) {
        capi_text(ctx, 404, "Not Found\n");
    }
    if (owns_dir) close(dir_fd);
}

int capi_static_mount(capi_app *app, const char *prefix, const char *root_dir, capi_static_options options) {
    if (!app || cp_app_frozen(app)) return -1;
    if (!prefix || !root_dir || !*root_dir)
        return cp_app_error(app, "static mount requires prefix and root_dir");
    if (options.index_file && !valid_segment(options.index_file, strlen(options.index_file), options.allow_dotfiles))
        return cp_app_error(app, "invalid static index_file");
    if (options.cache_control) {
        for (const char *p = options.cache_control; *p; ++p) {
            unsigned char c = (unsigned char)*p;
            if ((c < 32 && c != '\t') || c == 127)
                return cp_app_error(app, "invalid static cache_control");
        }
    }

    int root_fd = open(root_dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (root_fd < 0) return cp_app_error(app, "static root_dir cannot be opened as a directory");

    static_mount *m = calloc(1, sizeof(*m));
    if (!m) { close(root_fd); return cp_app_error(app, "out of memory"); }
    m->root_fd = root_fd;
    m->allow_dotfiles = options.allow_dotfiles;
    m->disable_ranges = options.disable_ranges;
    if (options.index_file) {
        m->index_file = cp_copystr(options.index_file, strlen(options.index_file));
        if (!m->index_file) goto nomem;
    }
    if (options.cache_control) {
        m->cache_control = cp_copystr(options.cache_control, strlen(options.cache_control));
        if (!m->cache_control) goto nomem;
    }

    if (cp_app_own(app, free_static, m)) { free_static(m); return -1; }
    capi_router *r = capi_router_new();
    if (!r) { cp_app_disown(app, m); goto nomem; }
    capi_openapi_op hidden = {.exclude = true};
    int rrc = capi_router_route_doc(r, CAPI_GET, "/*path", static_handler, m, &hidden);
    if (!rrc && m->index_file && strcmp(prefix, "") != 0 && strcmp(prefix, "/") != 0)
        rrc = capi_router_route_doc(r, CAPI_GET, "", static_handler, m, &hidden);
    if (rrc) {
        cp_app_error(app, capi_router_error(r));
        capi_router_free(r);
        cp_app_disown(app, m);
        free_static(m);
        return -1;
    }
    int irc = capi_include_router(app, prefix, r);
    capi_router_free(r);
    if (irc) { cp_app_disown(app, m); free_static(m); return -1; }
    return 0;
nomem:
    free_static(m);
    return cp_app_error(app, "out of memory");
}
