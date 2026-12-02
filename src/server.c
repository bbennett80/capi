#define _POSIX_C_SOURCE 200809L
#include "internal.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

#define CP_LISTENER UINT64_MAX
#define CP_WAKE (UINT64_MAX - 1)
#define CP_BATCH 128
#define CP_BUDGET (64 * 1024)
#define CP_SHRINK_THRESHOLD (64 * 1024)

typedef struct cp_connection {
    int fd;
    uint32_t generation;
    uint32_t active_pos;
    bool writing, closing, armed_write;
    cp_buf input, body, head;
    size_t body_len, sent, consumed, scan_offset;
    uint64_t activity, started;
    capi_ctx *ctx;
    capi_outcome failure;
    char remote_addr[48];
    size_t remote_addr_len;
} cp_connection;

struct capi_async {
    capi_server *server;
    cp_connection *connection;
    capi_ctx *ctx;
    capi_async *next;
    capi_async_done_fn done;
    void *data, *handler_data;
    cp_buf input, body; /* owned only after cancellation detaches the connection */
    uint64_t started;
    atomic_bool cancelled;
};

struct capi_server {
    capi_app *app;
    capi_server_options options;
    int listener, wake[2];
    cp_reactor reactor;
    uint16_t port;
    atomic_bool stop;
    _Atomic(capi_async *) completed;
    atomic_uint posting;
    capi_async *ready;
    size_t in_flight;
    bool running, registered_on_app;
    cp_connection *connections;
    uint32_t *active_slots;
    uint32_t *free_slots;
    size_t active, nfree;
    cp_poll_entry *poll_entries;
    atomic_size_t stat_active;
    atomic_size_t stat_in_flight;
    atomic_uint_fast64_t stat_accepted;
    atomic_uint_fast64_t stat_rejected_capacity;
    char error[160];
};

_Static_assert(ATOMIC_BOOL_LOCK_FREE == 2, "capi requires signal-safe lock-free atomic bool");

bool capi_async_available(const capi_ctx *ctx) {
    return ctx && ctx->server && ctx->async_allowed && !ctx->async && !ctx->failed &&
        !ctx->server->stop && ctx->server->in_flight < ctx->server->options.max_connections;
}

capi_async *capi_async_begin(capi_ctx *ctx) {
    if (!capi_async_available(ctx)) { errno = EAGAIN; return NULL; }
    capi_async *pending = calloc(1, sizeof(*pending));
    if (!pending) { cp_fail(ctx, CAPI_ERROR_OUT_OF_MEMORY, "capi_async_begin", ENOMEM); return NULL; }
    atomic_init(&pending->cancelled, false);
    pending->server = ctx->server;
    pending->connection = ctx->connection;
    pending->ctx = ctx;
    pending->handler_data = ctx->data;
    pending->started = cp_now_ms();
    ++ctx->server->in_flight;
    atomic_store_explicit(&ctx->server->stat_in_flight, ctx->server->in_flight, memory_order_relaxed);
    ctx->async = pending;
    return pending;
}

bool capi_async_cancelled(const capi_async *pending) {
    return !pending || atomic_load_explicit(&pending->cancelled, memory_order_acquire);
}

void capi_async_complete(capi_async *pending, capi_async_done_fn done, void *data) {
    if (!pending) return;
    capi_server *s = pending->server;
    /* Keep the server/wake pipe alive even if the loop consumes and frees the
     * token before this producer finishes its wakeup. No token access after CAS. */
    atomic_fetch_add_explicit(&s->posting, 1, memory_order_relaxed);
    pending->done = done;
    pending->data = data;
    capi_async *head = atomic_load_explicit(&s->completed, memory_order_relaxed);
    do { pending->next = head; }
    while (!atomic_compare_exchange_weak_explicit(&s->completed, &head, pending, memory_order_release, memory_order_relaxed));
    int saved = errno;
    char byte = 1;
    (void)write(s->wake[1], &byte, 1);
    errno = saved;
    atomic_fetch_sub_explicit(&s->posting, 1, memory_order_release);
}

uint64_t cp_now_ms(void) {
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now)) return 0;
    return (uint64_t)now.tv_sec * 1000 + (uint64_t)now.tv_nsec / 1000000;
}

static int fd_prepare(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) return -1;
    flags = fcntl(fd, F_GETFD, 0);
    return flags < 0 || fcntl(fd, F_SETFD, flags | FD_CLOEXEC) < 0 ? -1 : 0;
}

static uint64_t key_for(const capi_server *s, const cp_connection *c) {
    return ((uint64_t)c->generation << 32) | (uint32_t)(c - s->connections);
}

static void connection_close(capi_server *s, cp_connection *c, capi_outcome outcome) {
    if (c->fd < 0) return;
    cp_reactor_unwatch(&s->reactor, c->fd);
    close(c->fd);
    c->fd = -1;
    size_t wire_len = c->head.len + c->body_len;
    if (c->ctx && c->ctx->async) {
        capi_async *pending = c->ctx->async;
        atomic_store_explicit(&pending->cancelled, true, memory_order_release);
        pending->connection = NULL;
        pending->input = c->input;
        pending->body = c->body;
        pending->ctx->output = &pending->body;
        c->input = (cp_buf){0}; c->body = (cp_buf){0};
        cp_request_observe(pending->ctx, outcome, c->sent, wire_len);
    } else if (c->ctx) {
        cp_request_dispose(c->ctx);
        cp_request_observe(c->ctx, outcome, c->sent, wire_len);
        free(c->ctx);
    }
    c->ctx = NULL;
    free(c->input.data); free(c->body.data); free(c->head.data);
    c->input = (cp_buf){0}; c->body = (cp_buf){0}; c->head = (cp_buf){0};
    c->body_len = 0; c->armed_write = false;
    uint32_t slot = (uint32_t)(c - s->connections);
    uint32_t pos = c->active_pos;
    uint32_t last = s->active_slots[--s->active];
    atomic_store_explicit(&s->stat_active, s->active, memory_order_relaxed);
    if (pos < s->active) {
        s->active_slots[pos] = last;
        s->connections[last].active_pos = pos;
    }
    s->free_slots[s->nfree++] = slot;
}

static int server_error(capi_server *s, const char *operation) {
    char message[128];
    if (strerror_r(errno, message, sizeof(message)) != 0) snprintf(message, sizeof(message), "error %d", errno);
    snprintf(s->error, sizeof(s->error), "%s: %s", operation, message);
    /* Only mirror setup errors onto app when no live server is sharing it. */
    if (!s->registered_on_app && !cp_app_frozen(s->app))
        snprintf(s->app->error, sizeof(s->app->error), "%s", s->error);
    return -1;
}

const char *capi_server_error(const capi_server *s) { return s ? s->error : "null server"; }

void capi_server_get_stats(const capi_server *s, capi_server_stats *stats) {
    if (!s || !stats) return;
    stats->active_connections = atomic_load_explicit(&s->stat_active, memory_order_relaxed);
    stats->max_connections = s->options.max_connections;
    stats->in_flight_async = atomic_load_explicit(&s->stat_in_flight, memory_order_relaxed);
    stats->accepted_total = atomic_load_explicit(&s->stat_accepted, memory_order_relaxed);
    stats->rejected_capacity_total = atomic_load_explicit(&s->stat_rejected_capacity, memory_order_relaxed);
}

capi_server *capi_server_listen(capi_app *app, capi_server_options options) {
    if (!app) { errno = EINVAL; return NULL; }
    if (!options.max_connections) options.max_connections = 4096;
    if (!options.idle_timeout_ms) options.idle_timeout_ms = 15000;
    if (!options.request_timeout_ms) options.request_timeout_ms = 30000;
    if (!options.shutdown_timeout_ms) options.shutdown_timeout_ms = 5000;
    if (!options.async_timeout_ms) options.async_timeout_ms = 30000;
    if (options.max_connections > 65536) {
        if (!cp_app_frozen(app)) snprintf(app->error, sizeof(app->error), "max_connections exceeds 65536");
        errno = EINVAL; return NULL;
    }
    capi_server *s = calloc(1, sizeof(*s));
    if (!s) return NULL;
    s->app = app; s->options = options;
    atomic_init(&s->stop, false);
    atomic_init(&s->completed, NULL);
    atomic_init(&s->posting, 0);
    atomic_init(&s->stat_active, 0);
    atomic_init(&s->stat_in_flight, 0);
    atomic_init(&s->stat_accepted, 0);
    atomic_init(&s->stat_rejected_capacity, 0);
    s->listener = s->wake[0] = s->wake[1] = -1;
    s->reactor.fd = -1;
    s->connections = calloc(options.max_connections, sizeof(*s->connections));
    s->active_slots = calloc(options.max_connections, sizeof(*s->active_slots));
    s->free_slots = calloc(options.max_connections, sizeof(*s->free_slots));
    if (!s->connections || !s->active_slots || !s->free_slots) goto fail;
    for (size_t i = 0; i < options.max_connections; ++i) {
        s->connections[i].fd = -1;
        s->free_slots[i] = (uint32_t)(options.max_connections - 1 - i);
    }
    s->nfree = options.max_connections;
    if (cp_reactor_open(&s->reactor, options.max_connections)) goto fail;
    if (cp_reactor_uses_poll()) {
        s->poll_entries = calloc(options.max_connections + 2, sizeof(*s->poll_entries));
        if (!s->poll_entries) goto fail;
    }
    if (pipe(s->wake) || fd_prepare(s->wake[0]) || fd_prepare(s->wake[1])) goto fail;
    if (cp_reactor_watch_readonly(&s->reactor, s->wake[0], CP_WAKE)) goto fail;
    struct addrinfo hints = {0}, *addresses = NULL;
    char service[6];
    snprintf(service, sizeof(service), "%u", (unsigned)options.port);
    hints.ai_family = AF_UNSPEC; hints.ai_socktype = SOCK_STREAM; hints.ai_flags = AI_NUMERICSERV;
    int gai = getaddrinfo(options.host ? options.host : "127.0.0.1", service, &hints, &addresses);
    if (gai) {
        if (!cp_app_frozen(app)) snprintf(app->error, sizeof(app->error), "resolve bind address: %s", gai_strerror(gai));
        capi_server_free(s); errno = EINVAL; return NULL;
    }
    int last_errno = EADDRNOTAVAIL;
    for (struct addrinfo *a = addresses; a; a = a->ai_next) {
        int fd = socket(a->ai_family, a->ai_socktype, a->ai_protocol), one = 1;
        if (fd < 0) { last_errno = errno; continue; }
        (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        if (fd_prepare(fd) || bind(fd, a->ai_addr, a->ai_addrlen) || listen(fd, 1024)) {
            last_errno = errno; close(fd); continue;
        }
        s->listener = fd; break;
    }
    freeaddrinfo(addresses);
    if (s->listener < 0) { errno = last_errno; goto fail; }
    struct sockaddr_storage address;
    socklen_t length = sizeof(address);
    if (getsockname(s->listener, (struct sockaddr *)&address, &length)) goto fail;
    s->port = address.ss_family == AF_INET ? ntohs(((struct sockaddr_in *)&address)->sin_port) :
        ntohs(((struct sockaddr_in6 *)&address)->sin6_port);
    if (cp_reactor_watch_readonly(&s->reactor, s->listener, CP_LISTENER)) goto fail;
    atomic_fetch_add_explicit(&app->active_servers, 1, memory_order_acq_rel);
    s->registered_on_app = true;
    return s;
fail:
    {
        int saved = errno;
        server_error(s, "listen");
        capi_server_free(s);
        errno = saved;
    }
    return NULL;
}

uint16_t capi_server_port(const capi_server *s) { return s ? s->port : 0; }

void capi_server_stop(capi_server *s) {
    if (!s) return;
    int saved = errno;
    s->stop = 1;
    char byte = 1;
    (void)write(s->wake[1], &byte, 1);
    errno = saved;
}

void capi_server_free(capi_server *s) {
    if (!s) return;
    if (s->connections && s->active_slots) {
        while (s->active) connection_close(s, &s->connections[s->active_slots[s->active - 1]], CAPI_OUTCOME_SHUTDOWN);
    }
    if (s->registered_on_app && s->app)
        atomic_fetch_sub_explicit(&s->app->active_servers, 1, memory_order_acq_rel);
    if (s->listener >= 0) close(s->listener);
    if (s->wake[0] >= 0) close(s->wake[0]);
    if (s->wake[1] >= 0) close(s->wake[1]);
    cp_reactor_close(&s->reactor);
    free(s->connections);
    free(s->active_slots);
    free(s->free_slots);
    free(s->poll_entries);
    free(s);
}

static void format_peer_addr(const struct sockaddr_storage *addr, char out[48], size_t *out_len) {
    out[0] = '\0';
    *out_len = 0;
    const void *src = NULL;
    if (addr->ss_family == AF_INET) src = &((const struct sockaddr_in *)addr)->sin_addr;
    else if (addr->ss_family == AF_INET6) src = &((const struct sockaddr_in6 *)addr)->sin6_addr;
    if (src && inet_ntop(addr->ss_family, src, out, 48)) *out_len = strlen(out);
}

static void accept_connections(capi_server *s) {
    for (int accepted = 0; accepted < CP_BATCH && !s->stop; ++accepted) {
        struct sockaddr_storage peer = {0};
        socklen_t peer_len = sizeof(peer);
        int fd = accept(s->listener, (struct sockaddr *)&peer, &peer_len);
        if (fd < 0) {
            if (errno == EINTR) { --accepted; continue; }
            return;
        }
        if (!s->nfree) {
            atomic_fetch_add_explicit(&s->stat_rejected_capacity, 1, memory_order_relaxed);
            close(fd);
            continue;
        }
        if (fd_prepare(fd)) { close(fd); continue; }
        int one = 1;
        (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
#ifdef SO_NOSIGPIPE
        (void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
        uint32_t slot = s->free_slots[--s->nfree];
        cp_connection *c = &s->connections[slot];
        c->fd = fd;
        if (++c->generation == 0) ++c->generation;
        c->active_pos = (uint32_t)s->active;
        s->active_slots[s->active++] = slot;
        atomic_store_explicit(&s->stat_active, s->active, memory_order_relaxed);
        atomic_fetch_add_explicit(&s->stat_accepted, 1, memory_order_relaxed);
        format_peer_addr(&peer, c->remote_addr, &c->remote_addr_len);
        c->writing = c->closing = c->armed_write = false;
        c->body_len = c->sent = c->consumed = c->scan_offset = 0;
        c->started = 0; c->activity = cp_now_ms();
        c->failure = CAPI_OUTCOME_ERROR;
        if (cp_reactor_watch(&s->reactor, fd, key_for(s, c), false, true))
            connection_close(s, c, CAPI_OUTCOME_ERROR);
    }
}

static void request_memory_failure(capi_server *s, cp_connection *c, const char *operation) {
    if (c->ctx && c->ctx->active && !c->ctx->observed) {
        cp_fail(c->ctx, CAPI_ERROR_OUT_OF_MEMORY, operation, ENOMEM);
    } else {
        /* Report even when allocation of the persistent context/input failed. */
        capi_ctx snapshot = {.app = s->app, .active = true, .started_ms = c->started};
        cp_fail(&snapshot, CAPI_ERROR_OUT_OF_MEMORY, operation, ENOMEM);
        cp_request_observe(&snapshot, CAPI_OUTCOME_ERROR, 0, 0);
    }
    c->failure = CAPI_OUTCOME_ERROR;
}

static int io_failure(cp_connection *c, const char *operation, int error) {
    c->failure = error == ECONNRESET || error == EPIPE ? CAPI_OUTCOME_CLIENT_CLOSED : CAPI_OUTCOME_ERROR;
    if (c->failure == CAPI_OUTCOME_ERROR && c->ctx && c->ctx->active && !c->ctx->observed)
        cp_fail(c->ctx, CAPI_ERROR_IO, operation, error);
    return -1;
}

/* Returns 0 incomplete, 1 async started, 2 response ready to write, -1 fatal. */
static int prepare_request(capi_server *s, cp_connection *c) {
    if (!c->input.len) return 0;
    c->failure = CAPI_OUTCOME_ERROR;
    if (!c->ctx) {
        c->ctx = calloc(1, sizeof(*c->ctx));
        if (!c->ctx) { request_memory_failure(s, c, "request_context"); return -1; }
    }
    int result = cp_request_begin(c->ctx, s->app, c->input.data, c->input.len, &c->body,
                                  &c->consumed, &c->scan_offset, s, c, c->started,
                                  c->remote_addr, c->remote_addr_len);
    if (result != 1) return result;
    if (c->ctx->async) {
        cp_reactor_unwatch(&s->reactor, c->fd);
        c->armed_write = false;
        return 1;
    }
    if (cp_request_finish_parts(c->ctx, &c->head, &c->body_len, &c->closing) < 0) return -1;
    c->writing = true; c->sent = 0;
    return 2;
}

static ssize_t send_parts(cp_connection *c, size_t budget) {
    struct iovec iov[2];
    int niov = 0;
    if (c->sent < c->head.len) {
        size_t head_rem = c->head.len - c->sent;
        size_t take = head_rem < budget ? head_rem : budget;
        iov[niov++] = (struct iovec){.iov_base = c->head.data + c->sent, .iov_len = take};
        budget -= take;
        if (budget && c->body_len) {
            size_t btake = c->body_len < budget ? c->body_len : budget;
            iov[niov++] = (struct iovec){.iov_base = c->body.data, .iov_len = btake};
        }
    } else {
        size_t body_off = c->sent - c->head.len;
        size_t body_rem = c->body_len - body_off;
        size_t take = body_rem < budget ? body_rem : budget;
        iov[niov++] = (struct iovec){.iov_base = c->body.data + body_off, .iov_len = take};
    }
#ifdef MSG_NOSIGNAL
    struct msghdr msg = {0};
    msg.msg_iov = iov;
#ifdef __linux__
    msg.msg_iovlen = (size_t)niov;
#else
    msg.msg_iovlen = niov;
#endif
    return sendmsg(c->fd, &msg, MSG_NOSIGNAL);
#else
    return writev(c->fd, iov, niov);
#endif
}

/* Iteratively drains pending response and any pipelined requests within budget. */
static int drive_write(capi_server *s, cp_connection *c, size_t *budget) {
    while (*budget && c->writing) {
        ssize_t n = send_parts(c, *budget);
        if (n < 0) {
            if (errno == EINTR) continue;
            return errno == EAGAIN || errno == EWOULDBLOCK ? 0 : io_failure(c, "send", errno);
        }
        if (!n) return io_failure(c, "send", EIO);
        c->activity = cp_now_ms();
        c->sent += (size_t)n;
        *budget -= (size_t)n;
        size_t total = c->head.len + c->body_len;
        if (c->sent != total) continue;
        cp_request_observe(c->ctx, CAPI_OUTCOME_SENT, c->sent, total);
        if (c->closing || s->stop) { c->failure = CAPI_OUTCOME_SENT; return -1; }
        size_t remaining = c->input.len - c->consumed;
        if (remaining) memmove(c->input.data, c->input.data + c->consumed, remaining);
        c->input.len = remaining;
        c->head.len = c->body.len = c->body_len = 0;
        c->sent = c->consumed = c->scan_offset = 0;
        c->failure = CAPI_OUTCOME_ERROR;
        c->writing = false;
        c->started = remaining ? c->activity : 0;
        if (!remaining) {
            cp_buf_shrink(&c->input, CP_SHRINK_THRESHOLD);
            cp_buf_shrink(&c->body, CP_SHRINK_THRESHOLD);
            cp_buf_shrink(&c->head, 16384);
            break;
        }
        int next = prepare_request(s, c);
        if (next < 0) return -1;
        if (next != 2) break;
    }
    return 0;
}

static int sync_watch(capi_server *s, cp_connection *c, bool add) {
    if (c->ctx && c->ctx->async) return 0;
    if (!add && c->writing == c->armed_write) return 0;
    if (cp_reactor_watch(&s->reactor, c->fd, key_for(s, c), c->writing, add))
        return io_failure(c, "reactor_watch", errno);
    c->armed_write = c->writing;
    return 0;
}

static int read_connection(capi_server *s, cp_connection *c) {
    size_t budget = CP_BUDGET;
    size_t limit = s->app->limits.max_header_bytes + s->app->limits.max_body_bytes;
    while (budget) {
        char bytes[8192];
        size_t amount = limit - c->input.len;
        if (amount > sizeof(bytes)) amount = sizeof(bytes);
        if (amount > budget) amount = budget;
        if (!amount) return -1;
        ssize_t n = recv(c->fd, bytes, amount, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return errno == EAGAIN || errno == EWOULDBLOCK ? 0 : io_failure(c, "recv", errno);
        }
        if (!n) { c->failure = CAPI_OUTCOME_CLIENT_CLOSED; return -1; }
        c->activity = cp_now_ms();
        if (!c->started) c->started = c->activity;
        if (cp_buf_append(&c->input, bytes, (size_t)n, limit) != CP_BUF_OK) {
            request_memory_failure(s, c, "receive_buffer"); return -1;
        }
        budget -= (size_t)n;
        int prepared = prepare_request(s, c);
        if (prepared < 0) return -1;
        if (prepared == 1) return 0;
        if (prepared == 2) {
            size_t write_budget = CP_BUDGET;
            if (drive_write(s, c, &write_budget) < 0) return -1;
            return sync_watch(s, c, false);
        }
    }
    return 0;
}

static int write_connection(capi_server *s, cp_connection *c) {
    size_t budget = CP_BUDGET;
    if (drive_write(s, c, &budget) < 0) return -1;
    return sync_watch(s, c, false);
}

static void drain_completions(capi_server *s) {
    if (!s->ready) {
        capi_async *stack = atomic_exchange_explicit(&s->completed, NULL, memory_order_acquire);
        while (stack) {
            capi_async *next = stack->next;
            stack->next = s->ready;
            s->ready = stack;
            stack = next;
        }
    }
    for (size_t i = 0; i < CP_BATCH && s->ready; ++i) {
        capi_async *pending = s->ready;
        s->ready = pending->next;
        cp_connection *c = pending->connection;
        capi_ctx *ctx = pending->ctx;
        if (!c) {
            if (pending->done) pending->done(NULL, pending->data);
            cp_request_dispose(ctx);
            free(ctx); free(pending->input.data); free(pending->body.data);
        } else {
            ctx->data = pending->handler_data;
            if (pending->done) pending->done(ctx, pending->data);
            ctx->data = NULL;
            ctx->async = NULL;
            if (cp_request_finish_parts(ctx, &c->head, &c->body_len, &c->closing) < 0) {
                connection_close(s, c, CAPI_OUTCOME_ERROR);
            } else {
                c->writing = true; c->sent = 0; c->activity = cp_now_ms();
                size_t budget = CP_BUDGET;
                if (drive_write(s, c, &budget) < 0 || sync_watch(s, c, true) < 0)
                    connection_close(s, c, c->failure);
            }
        }
        --s->in_flight;
        atomic_store_explicit(&s->stat_in_flight, s->in_flight, memory_order_relaxed);
        free(pending);
    }
}

static size_t build_poll_entries(capi_server *s) {
    if (!s->poll_entries) return 0;
    size_t n = 0;
    if (s->listener >= 0) s->poll_entries[n++] = (cp_poll_entry){s->listener, CP_LISTENER, false};
    s->poll_entries[n++] = (cp_poll_entry){s->wake[0], CP_WAKE, false};
    for (size_t i = 0; i < s->active; ++i) {
        cp_connection *c = &s->connections[s->active_slots[i]];
        if (c->fd < 0 || (c->ctx && c->ctx->async)) continue;
        s->poll_entries[n++] = (cp_poll_entry){c->fd, key_for(s, c), c->writing};
    }
    return n;
}

int capi_server_run(capi_server *s) {
    if (!s || s->running || s->listener < 0) { errno = EINVAL; return -1; }
    s->running = true;
    uint64_t stopping = 0;
    uint64_t next_sweep = cp_now_ms() + 50;
    int result = 0;
    bool reactor_failed = false;
    for (;;) {
        uint64_t now = cp_now_ms();
        if (s->stop && !stopping) {
            stopping = now;
            cp_reactor_unwatch_readonly(&s->reactor, s->listener);
            close(s->listener); s->listener = -1;
            for (size_t i = s->active; i-- > 0;) {
                cp_connection *c = &s->connections[s->active_slots[i]];
                if (!c->writing) connection_close(s, c, CAPI_OUTCOME_SHUTDOWN);
            }
        }
        if (stopping && s->active && now - stopping >= s->options.shutdown_timeout_ms) {
            while (s->active) connection_close(s, &s->connections[s->active_slots[s->active - 1]], CAPI_OUTCOME_SHUTDOWN);
        }
        drain_completions(s);
        if (stopping && !s->active && !s->in_flight && !atomic_load_explicit(&s->posting, memory_order_acquire)) break;
        cp_event events[CP_BATCH];
        int count;
        if (reactor_failed) {
            struct pollfd wake = {s->wake[0], POLLIN, 0};
            (void)poll(&wake, 1, s->ready ? 0 : 50);
            count = 1; events[0] = (cp_event){CP_WAKE, true, false, false};
        } else {
            size_t npoll = build_poll_entries(s);
            count = cp_reactor_wait(&s->reactor, events, CP_BATCH, s->ready ? 0 : 50, s->poll_entries, npoll);
        }
        if (count < 0) {
            if (errno == EINTR) continue;
            int error = errno;
            result = server_error(s, "event wait"); reactor_failed = true;
            capi_server_stop(s);
            while (s->active) {
                cp_connection *c = &s->connections[s->active_slots[s->active - 1]];
                if (c->ctx && !c->ctx->observed) cp_fail(c->ctx, CAPI_ERROR_IO, "event_wait", error);
                connection_close(s, c, CAPI_OUTCOME_ERROR);
            }
            continue;
        }
        for (int i = 0; i < count; ++i) {
            cp_event e = events[i];
            if (e.key == CP_WAKE) { char bytes[128]; while (read(s->wake[0], bytes, sizeof(bytes)) > 0) {} continue; }
            if (e.key == CP_LISTENER) { if (s->listener >= 0 && !s->stop) accept_connections(s); continue; }
            uint32_t slot = (uint32_t)e.key, generation = (uint32_t)(e.key >> 32);
            if (slot >= s->options.max_connections) continue;
            cp_connection *c = &s->connections[slot];
            if (c->fd < 0 || c->generation != generation) continue;
            if (c->ctx && c->ctx->async) continue;
            if (s->stop && !c->writing) { connection_close(s, c, CAPI_OUTCOME_SHUTDOWN); continue; }
            if (e.error) {
                int error = EIO; socklen_t size = sizeof(error);
                if (getsockopt(c->fd, SOL_SOCKET, SO_ERROR, &error, &size) || !error) error = EIO;
                io_failure(c, "socket_event", error);
                connection_close(s, c, c->failure); continue;
            }
            if ((e.read && !c->writing && read_connection(s, c) < 0) ||
                (e.write && c->writing && write_connection(s, c) < 0)) connection_close(s, c, c->failure);
        }
        now = cp_now_ms();
        if (now < next_sweep) continue;
        next_sweep = now + 50;
        for (size_t i = s->active; i-- > 0;) {
            cp_connection *c = &s->connections[s->active_slots[i]];
            if (c->ctx && c->ctx->async) {
                if (now - c->ctx->async->started >= s->options.async_timeout_ms) connection_close(s, c, CAPI_OUTCOME_TIMEOUT);
                continue;
            }
            if (now - c->activity >= s->options.idle_timeout_ms ||
                (!c->writing && c->started && now - c->started >= s->options.request_timeout_ms))
                connection_close(s, c, CAPI_OUTCOME_TIMEOUT);
        }
    }
    while (s->active) connection_close(s, &s->connections[s->active_slots[s->active - 1]], CAPI_OUTCOME_SHUTDOWN);
    s->running = false;
    return result;
}
