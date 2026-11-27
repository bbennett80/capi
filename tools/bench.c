#define _POSIX_C_SOURCE 200809L
/* A deliberately small HTTP/1.1 loopback load generator, written in C.
 * One in-flight request per connection; reports end-to-end latency. */
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <netdb.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

enum { BENCH_INIT_BUF = 4096, BENCH_MAX_BUF = 65536 };

typedef struct {
    int fd;
    size_t sent, used, cap, expected;
    uint64_t started;
    char *buffer;
} client;

static uint64_t microseconds(void) {
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000 + (uint64_t)t.tv_nsec / 1000;
}
static int compare(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}
static unsigned long number(const char *s, unsigned long max) {
    char *end; errno = 0; unsigned long n = strtoul(s, &end, 10);
    if (errno || !*s || *end || !n || n > max) return 0;
    return n;
}
static bool header_prefix(const char *line, const char *name) {
    for (; *name; ++line, ++name) {
        unsigned char a = (unsigned char)*line, b = (unsigned char)*name;
        if (a >= 'A' && a <= 'Z') a += 'a' - 'A';
        if (b >= 'A' && b <= 'Z') b += 'a' - 'A';
        if (a != b) return false;
    }
    return true;
}
static bool find_content_length(const char *head, const char *end, size_t *out) {
    const char *p = strstr(head, "\r\n");
    if (!p || p >= end) return false;
    p += 2;
    while (p < end) {
        const char *nl = strstr(p, "\r\n");
        if (!nl || nl > end) return false;
        if (header_prefix(p, "content-length:")) {
            const char *v = p + 15;
            while (v < nl && (*v == ' ' || *v == '\t')) ++v;
            if (v == nl) return false;
            size_t value = 0;
            for (; v < nl && *v != ' ' && *v != '\t'; ++v) {
                if (*v < '0' || *v > '9') return false;
                if (value > (BENCH_MAX_BUF - (size_t)(*v - '0')) / 10) return false;
                value = value * 10 + (size_t)(*v - '0');
            }
            while (v < nl && (*v == ' ' || *v == '\t')) ++v;
            if (v != nl) return false;
            *out = value;
            return true;
        }
        p = nl + 2;
    }
    return false;
}
static int grow_client_buffer(client *c) {
    if (c->cap >= BENCH_MAX_BUF) return -1;
    size_t next = c->cap ? c->cap * 2 : BENCH_INIT_BUF;
    if (next > BENCH_MAX_BUF) next = BENCH_MAX_BUF;
    char *p = realloc(c->buffer, next);
    if (!p) return -1;
    c->buffer = p; c->cap = next;
    return 0;
}

int main(int argc, char **argv) {
    bool csv = false;
    const char *path = "/";
    if (argc < 5 || argc > 7) {
        fputs("usage: capi_bench <host> <port> <connections> <requests> [path] [--csv]\n", stderr); return 1;
    }
    for (int i = 5; i < argc; ++i) {
        if (!strcmp(argv[i], "--csv") && !csv) csv = true;
        else if (path[0] == '/' && path[1] == '\0' && argv[i][0] == '/') path = argv[i];
        else { fputs("usage: capi_bench <host> <port> <connections> <requests> [path] [--csv]\n", stderr); return 1; }
    }
    if (path[0] != '/' || strlen(path) > 2048) { fputs("invalid path\n", stderr); return 1; }
    for (const unsigned char *p = (const unsigned char *)path; *p; ++p)
        if (*p <= 32 || *p == 127) { fputs("invalid path\n", stderr); return 1; }
    char request[2112];
    int request_size = snprintf(request, sizeof(request), "GET %s HTTP/1.1\r\nHost: localhost\r\n\r\n", path);
    if (request_size < 0 || (size_t)request_size >= sizeof(request)) return 1;
    size_t request_len = (size_t)request_size;
    unsigned long port = number(argv[2], 65535), concurrency = number(argv[3], 4096), total = number(argv[4], 10000000);
    if (!port || !concurrency || !total || concurrency > total) {
        fputs("invalid numeric arguments\n", stderr); return 1;
    }
    struct addrinfo hints = {0}, *addresses = NULL;
    hints.ai_family = AF_UNSPEC; hints.ai_socktype = SOCK_STREAM; hints.ai_flags = AI_NUMERICSERV;
    if (getaddrinfo(argv[1], argv[2], &hints, &addresses) || !addresses) {
        fputs("invalid host address\n", stderr); return 1;
    }
    signal(SIGPIPE, SIG_IGN);
    client *clients = calloc(concurrency, sizeof(*clients));
    struct pollfd *fds = calloc(concurrency, sizeof(*fds));
    uint64_t *latency = calloc(total, sizeof(*latency));
    if (!clients || !fds || !latency) { freeaddrinfo(addresses); free(clients); free(fds); free(latency); return 1; }
    for (unsigned long i = 0; i < concurrency; ++i) clients[i].fd = -1;
    int result = 1;
    for (unsigned long i = 0; i < concurrency; ++i) {
        int fd = -1;
        for (struct addrinfo *a = addresses; a; a = a->ai_next) {
            fd = socket(a->ai_family, a->ai_socktype, a->ai_protocol);
            if (fd < 0) continue;
            int one = 1;
            (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
            if (connect(fd, a->ai_addr, a->ai_addrlen) == 0) break;
            close(fd); fd = -1;
        }
        if (fd < 0) { perror("connect"); goto done; }
        clients[i].fd = fd;
        if (grow_client_buffer(&clients[i])) { fputs("out of memory\n", stderr); goto done; }
        int flags = fcntl(fd, F_GETFL, 0);
        if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK)) { perror("nonblocking"); goto done; }
        fds[i] = (struct pollfd){fd, POLLOUT, 0};
    }
    freeaddrinfo(addresses); addresses = NULL;
    unsigned long started = 0, completed = 0;
    uint64_t wire_bytes = 0;
    uint64_t begin = microseconds();
    while (completed < total) {
        int ready = poll(fds, (nfds_t)concurrency, 5000);
        if (ready < 0 && errno == EINTR) continue;
        if (ready <= 0) { fputs("load generator stalled\n", stderr); goto done; }
        for (unsigned long i = 0; i < concurrency; ++i) {
            client *c = &clients[i];
            short event = fds[i].revents;
            if (event & (POLLERR | POLLNVAL)) { fputs("connection error\n", stderr); goto done; }
            if (event & POLLOUT) {
                if (!c->started && started < total) { c->started = microseconds(); ++started; }
                if (c->started) {
                    ssize_t n = send(c->fd, request + c->sent, request_len - c->sent, 0);
                    if (n < 0) { if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) continue; perror("send"); goto done; }
                    c->sent += (size_t)n;
                    if (c->sent == request_len) fds[i].events = POLLIN;
                } else {
                    fds[i].events = 0;
                }
            }
            if (event & (POLLIN | POLLHUP)) {
                if (c->used + 1 >= c->cap && grow_client_buffer(c)) {
                    fputs("response too large (limit 64 KiB)\n", stderr); goto done;
                }
                ssize_t n = recv(c->fd, c->buffer + c->used, c->cap - c->used - 1, 0);
                if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) continue;
                if (n <= 0) { fputs("server closed a connection\n", stderr); goto done; }
                c->used += (size_t)n; c->buffer[c->used] = 0;
                if (!c->expected) {
                    char *end = strstr(c->buffer, "\r\n\r\n");
                    if (end) {
                        size_t body = 0;
                        if (strncmp(c->buffer, "HTTP/1.1 200 ", 13) || !find_content_length(c->buffer, end + 2, &body)) {
                            fputs("expected 200 response with Content-Length\n", stderr); goto done;
                        }
                        size_t head = (size_t)(end + 4 - c->buffer);
                        if (body > BENCH_MAX_BUF - 1 - head) { fputs("response too large (limit 64 KiB)\n", stderr); goto done; }
                        c->expected = head + body;
                    }
                }
                if (c->expected) {
                    if (c->used > c->expected) { fputs("unexpected trailing bytes in response\n", stderr); goto done; }
                    if (c->used == c->expected) {
                        wire_bytes += c->used;
                        latency[completed++] = microseconds() - c->started;
                        c->started = 0; c->sent = c->used = c->expected = 0;
                        fds[i].events = started < total ? POLLOUT : 0;
                    }
                }
            }
        }
    }
    double seconds = (double)(microseconds() - begin) / 1000000.0;
    qsort(latency, total, sizeof(*latency), compare);
    double p50 = (double)latency[total / 2] / 1000.0;
    double p95 = (double)latency[(total - 1) * 95 / 100] / 1000.0;
    double p99 = (double)latency[(total - 1) * 99 / 100] / 1000.0;
    if (csv) {
        /* connections,requests,seconds,rps,p50_ms,p95_ms,p99_ms,wire_bytes */
        printf("%lu,%lu,%.6f,%.3f,%.3f,%.3f,%.3f,%" PRIu64 "\n",
               concurrency, total, seconds, (double)total / seconds, p50, p95, p99, wire_bytes);
    } else {
        printf("%lu requests · %lu connections · %.3f s\n", total, concurrency, seconds);
        printf("%.0f requests/s\n", (double)total / seconds);
        printf("latency: p50 %.3f ms · p95 %.3f ms · p99 %.3f ms\n", p50, p95, p99);
    }
    result = 0;
done:
    if (addresses) freeaddrinfo(addresses);
    for (unsigned long i = 0; i < concurrency; ++i) {
        if (clients[i].fd >= 0) close(clients[i].fd);
        free(clients[i].buffer);
    }
    free(clients); free(fds); free(latency); return result;
}
