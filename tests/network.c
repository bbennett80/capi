#define _POSIX_C_SOURCE 200809L
#include "capi.h"
#include "capi_async.h"
#include "net_support.h"
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>

static unsigned checks;
static pid_t child;
static capi_server *server;
static char large_body[256 * 1024];
static char huge_body[4 * 1024 * 1024];
static unsigned reported_sent, reported_timeout, reported_closed, reported_partial;
#define CHECK(expr) do { ++checks; if (!(expr)) { fprintf(stderr, "%s:%d: %s (errno %d)\n", __FILE__, __LINE__, #expr, errno); if (child > 0) { kill(child, SIGKILL); waitpid(child, NULL, 0); } exit(1); } } while (0)
static void stop(int n) { (void)n; capi_server_stop(server); }
static void hello(capi_ctx *ctx) { capi_text(ctx, 200, "hello"); }
static void deferred_done(capi_ctx *ctx, void *data) {
    CHECK(ctx && data == (void *)server);
    CHECK(capi_str_eq(capi_path(ctx), "/deferred"));
    CHECK(!strcmp(capi_data(ctx), "registration"));
    CHECK(!capi_async_available(ctx));
    capi_text(ctx, 200, "deferred");
}
static void deferred(capi_ctx *ctx) {
    CHECK(capi_async_available(ctx));
    capi_async *pending = capi_async_begin(ctx); CHECK(pending);
    CHECK(capi_async_begin(ctx) == NULL);
    CHECK(!capi_async_cancelled(pending));
    capi_async_complete(pending, deferred_done, server);
}
static void echo(capi_ctx *ctx) { capi_str body = capi_body(ctx); capi_write(ctx, body.data, body.len); }
static void large(capi_ctx *ctx) { capi_write(ctx, large_body, sizeof(large_body)); }
static void huge(capi_ctx *ctx) { capi_write(ctx, huge_body, sizeof(huge_body)); }
static void shutdown_handler(capi_ctx *ctx) { large(ctx); capi_server_stop(server); }
static void observe(const capi_request_report *report, void *data) {
    (void)data;
    CHECK(report->id != 0);
    if (report->outcome == CAPI_OUTCOME_SENT) {
        CHECK(report->status == 200 || report->status == 400);
        CHECK(report->response_bytes == report->bytes_sent && report->bytes_sent > 0);
        ++reported_sent;
    } else if (report->outcome == CAPI_OUTCOME_TIMEOUT) {
        CHECK(report->status == 0 && report->bytes_sent == 0); ++reported_timeout;
    } else if (report->outcome == CAPI_OUTCOME_CLIENT_CLOSED) {
        if (report->status == 200 && report->bytes_sent > 0 && report->bytes_sent < report->response_bytes)
            ++reported_partial;
        else
            CHECK(report->status == 0 && report->bytes_sent == 0);
        ++reported_closed;
    } else CHECK(report->outcome == CAPI_OUTCOME_SHUTDOWN);
}
static void pause_ms(long ms) { net_pause_ms(ms); }
static int connect_to(uint16_t port) { int fd = net_connect_v4(port, 3); CHECK(fd >= 0); return fd; }
static void send_bytes(int fd, const void *data, size_t size) { CHECK(net_send_all(fd, data, size) == 0); }
static size_t receive_all(int fd, char *out, size_t cap) {
    size_t len = 0;
    for (;;) {
        CHECK(len < cap);
        ssize_t n = recv(fd, out + len, cap - len, 0);
        if (n < 0 && errno == EINTR) continue;
        CHECK(n >= 0);
        if (!n) return len;
        len += (size_t)n;
    }
}
static void receive_response(int fd, const char *body, size_t len) {
    char headers[2048]; size_t used = 0;
    while (used < 4 || memcmp(headers + used - 4, "\r\n\r\n", 4)) {
        CHECK(used < sizeof(headers) - 1);
        CHECK(recv(fd, headers + used, 1, 0) == 1); ++used;
    }
    headers[used] = 0;
    CHECK(strstr(headers, " 200 ") != NULL);
    char *cl = strstr(headers, "Content-Length: "); CHECK(cl);
    CHECK(strtoull(cl + 16, NULL, 10) == len);
    size_t at = 0; char buffer[4096];
    while (at < len) {
        size_t amount = len - at; if (amount > sizeof(buffer)) amount = sizeof(buffer);
        ssize_t n = recv(fd, buffer, amount, 0); CHECK(n > 0);
        CHECK(!memcmp(body + at, buffer, (size_t)n)); at += (size_t)n;
    }
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    memset(large_body, 'z', sizeof(large_body));
    memset(huge_body, 'm', sizeof(huge_body));
    capi_app *app = capi_app_new(); CHECK(app);
    capi_on_finish(app, observe, NULL);
    CHECK(capi_route(app, CAPI_GET, "/", hello, NULL) == 0);
    CHECK(capi_route(app, CAPI_POST, "/echo", echo, NULL) == 0);
    CHECK(capi_route(app, CAPI_GET, "/large", large, NULL) == 0);
    CHECK(capi_route(app, CAPI_GET, "/huge", huge, NULL) == 0);
    CHECK(capi_route(app, CAPI_GET, "/stop", shutdown_handler, NULL) == 0);
    CHECK(capi_route(app, CAPI_GET, "/deferred", deferred, "registration") == 0);
    /* Live-app freeze guard: mutations are rejected while a server holds the app. */
    capi_server *guard = capi_server_listen(app, (capi_server_options){0}); CHECK(guard);
    CHECK(capi_server_error(guard)[0] == '\0');
    CHECK(capi_server_error(NULL)[0] != '\0');
    CHECK(capi_route(app, CAPI_GET, "/late", hello, NULL) == -1);
    CHECK(capi_use(app, "/", hello, NULL) == -1);
    CHECK(capi_app_limits(app, capi_limits_default()) == -1);
    capi_router *tmp_router = capi_router_new(); CHECK(tmp_router);
    CHECK(capi_router_route(tmp_router, CAPI_GET, "/r", hello, NULL) == 0);
    CHECK(capi_include_router(app, "/late", tmp_router) == -1);
    capi_router_free(tmp_router);
    capi_server_free(guard);
    CHECK(capi_route(app, CAPI_GET, "/after_free", hello, NULL) == 0);
    int startup[2]; CHECK(pipe(startup) == 0);
    child = fork(); CHECK(child >= 0);
    if (!child) {
        close(startup[0]);
        server = capi_server_listen(app, (capi_server_options){.idle_timeout_ms = 400, .request_timeout_ms = 180,
            .shutdown_timeout_ms = 1000, .max_connections = 64});
        if (!server) fprintf(stderr, "listen: %s\n", capi_app_error(app));
        CHECK(server);
        uint16_t selected = capi_server_port(server);
        CHECK(write(startup[1], &selected, sizeof(selected)) == (ssize_t)sizeof(selected));
        close(startup[1]);
        signal(SIGTERM, stop);
        int result = capi_server_run(server);
        CHECK(reported_sent > 100 && reported_timeout > 0 && reported_closed > 0 && reported_partial > 0);
        capi_server_free(server); capi_app_free(app); exit(result ? 1 : 0);
    }
    close(startup[1]);
    uint16_t port;
    CHECK(read(startup[0], &port, sizeof(port)) == (ssize_t)sizeof(port));
    close(startup[0]); CHECK(port != 0);
    capi_app_free(app);
    int fd = connect_to(port);
    const char *request = "GET / HTTP/1.1\r\nHost: x\r\n\r\n";
    for (size_t i = 0; i < strlen(request); ++i) send_bytes(fd, request + i, 1);
    receive_response(fd, "hello", 5);
    /* Repeated keep-alive requests reuse a connection and its buffers. */
    for (int i = 0; i < 100; ++i) { send_bytes(fd, request, strlen(request)); receive_response(fd, "hello", 5); }
    close(fd);

    fd = connect_to(port);
    const char *deferred_request = "GET /deferred HTTP/1.1\r\nHost: x\r\n\r\n";
    send_bytes(fd, deferred_request, strlen(deferred_request)); receive_response(fd, "deferred", 8); close(fd);

    fd = connect_to(port);
    char pipeline[4096] = "";
    for (int i = 0; i < 30; ++i) strcat(pipeline, request);
    strcat(pipeline, "GET / HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n");
    send_bytes(fd, pipeline, strlen(pipeline));
    char output[16384]; size_t length = receive_all(fd, output, sizeof(output) - 1); output[length] = 0;
    unsigned responses = 0; char *next = output;
    while ((next = strstr(next, "HTTP/1.1 200"))) { ++responses; ++next; }
    CHECK(responses == 31); close(fd);

    fd = connect_to(port);
    const char binary[] = "POST /echo HTTP/1.1\r\nHost: x\r\nContent-Length: 5\r\n\r\na\0b\r\n";
    send_bytes(fd, binary, sizeof(binary) - 1); CHECK(shutdown(fd, SHUT_WR) == 0);
    receive_response(fd, "a\0b\r\n", 5); CHECK(recv(fd, output, sizeof(output), 0) == 0); close(fd);

    fd = connect_to(port);
    const char *big_request = "GET /large HTTP/1.1\r\nHost: x\r\n\r\n";
    send_bytes(fd, big_request, strlen(big_request)); receive_response(fd, large_body, sizeof(large_body)); close(fd);

    int clients[32];
    for (size_t i = 0; i < 32; ++i) { clients[i] = connect_to(port); send_bytes(clients[i], request, strlen(request)); }
    for (size_t i = 0; i < 32; ++i) { receive_response(clients[i], "hello", 5); close(clients[i]); }

    fd = connect_to(port); pause_ms(500); CHECK(recv(fd, output, sizeof(output), 0) == 0); close(fd);
    fd = connect_to(port); send_bytes(fd, "GET / ", 6); pause_ms(110); send_bytes(fd, "H", 1);
    pause_ms(120); CHECK(recv(fd, output, sizeof(output), 0) == 0); close(fd);

    fd = connect_to(port);
    const char aborted[] = "GET /aborted HTTP/1.1\r\nHost: x\r\n";
    send_bytes(fd, aborted, sizeof(aborted) - 1); CHECK(shutdown(fd, SHUT_WR) == 0);
    CHECK(recv(fd, output, sizeof(output), 0) == 0); close(fd);

    fd = connect_to(port);
    const char *malformed = "POST /echo HTTP/1.1\r\nHost: x\r\nContent-Length: 1\r\nTransfer-Encoding: chunked\r\n\r\nx";
    send_bytes(fd, malformed, strlen(malformed)); length = receive_all(fd, output, sizeof(output) - 1); output[length] = 0;
    CHECK(strstr(output, " 400 ")); close(fd);

    /* Write backpressure & partial-send observability: read only headers of 4 MiB response, then abort. */
    fd = connect_to(port);
    int small_rcv = 4096;
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &small_rcv, sizeof(small_rcv));
    const char *huge_req = "GET /huge HTTP/1.1\r\nHost: x\r\n\r\n";
    send_bytes(fd, huge_req, strlen(huge_req));
    char partial[64]; CHECK(recv(fd, partial, sizeof(partial), 0) > 0);
    struct linger abort_linger = {.l_onoff = 1, .l_linger = 0};
    (void)setsockopt(fd, SOL_SOCKET, SO_LINGER, &abort_linger, sizeof(abort_linger));
    close(fd);
    pause_ms(40);

    /* Stop from a handler: pending response must fully drain before exit. */
    fd = connect_to(port);
    const char *shutdown_request = "GET /stop HTTP/1.1\r\nHost: x\r\n\r\n";
    send_bytes(fd, shutdown_request, strlen(shutdown_request)); receive_response(fd, large_body, sizeof(large_body));
    CHECK(recv(fd, output, sizeof(output), 0) == 0); close(fd);
    int status; CHECK(waitpid(child, &status, 0) == child); child = 0;
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    /* A signal wakes an otherwise idle event loop and exits cleanly. */
    CHECK(pipe(startup) == 0);
    child = fork(); CHECK(child >= 0);
    if (!child) {
        close(startup[0]);
        app = capi_app_new(); CHECK(app);
        server = capi_server_listen(app, (capi_server_options){0}); CHECK(server);
        signal(SIGTERM, stop);
        uint16_t selected = capi_server_port(server);
        CHECK(write(startup[1], &selected, sizeof(selected)) == (ssize_t)sizeof(selected));
        close(startup[1]);
        int result = capi_server_run(server);
        capi_server_free(server); capi_app_free(app); exit(result ? 1 : 0);
    }
    close(startup[1]); CHECK(read(startup[0], &port, sizeof(port)) == (ssize_t)sizeof(port)); close(startup[0]);
    CHECK(kill(child, SIGTERM) == 0);
    CHECK(waitpid(child, &status, 0) == child); child = 0;
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);

    /* Connection saturation (max_connections = 2) closes excess sockets and recovers. */
    CHECK(pipe(startup) == 0);
    child = fork(); CHECK(child >= 0);
    if (!child) {
        close(startup[0]);
        app = capi_app_new(); CHECK(app);
        CHECK(capi_route(app, CAPI_GET, "/", hello, NULL) == 0);
        server = capi_server_listen(app, (capi_server_options){.max_connections = 2, .idle_timeout_ms = 2000}); CHECK(server);
        signal(SIGTERM, stop);
        uint16_t selected = capi_server_port(server);
        CHECK(write(startup[1], &selected, sizeof(selected)) == (ssize_t)sizeof(selected));
        close(startup[1]);
        int result = capi_server_run(server);
        capi_server_free(server); capi_app_free(app); exit(result ? 1 : 0);
    }
    close(startup[1]); CHECK(read(startup[0], &port, sizeof(port)) == (ssize_t)sizeof(port)); close(startup[0]);
    int c1 = connect_to(port), c2 = connect_to(port);
    send_bytes(c1, request, strlen(request)); receive_response(c1, "hello", 5);
    send_bytes(c2, request, strlen(request)); receive_response(c2, "hello", 5);
    int excess = connect_to(port);
    ssize_t ex = recv(excess, output, sizeof(output), 0);
    CHECK(ex == 0 || (ex < 0 && (errno == ECONNRESET || errno == EAGAIN || errno == EWOULDBLOCK)));
    close(excess); close(c1); close(c2);
    pause_ms(30);
    int recovered = connect_to(port);
    send_bytes(recovered, request, strlen(request)); receive_response(recovered, "hello", 5);
    close(recovered);
    CHECK(kill(child, SIGTERM) == 0);
    CHECK(waitpid(child, &status, 0) == child); child = 0;
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);

    /* IPv6 loopback (::1) listen/connect when host supports IPv6. */
    app = capi_app_new(); CHECK(app);
    CHECK(capi_route(app, CAPI_GET, "/", hello, NULL) == 0);
    capi_server *v6 = capi_server_listen(app, (capi_server_options){.host = "::1", .port = 0});
    if (v6) {
        uint16_t v6port = capi_server_port(v6);
        capi_server_free(v6);
        CHECK(v6port != 0);
        CHECK(pipe(startup) == 0);
        child = fork(); CHECK(child >= 0);
        if (!child) {
            close(startup[0]);
            server = capi_server_listen(app, (capi_server_options){.host = "::1", .port = 0}); CHECK(server);
            signal(SIGTERM, stop);
            uint16_t selected = capi_server_port(server);
            CHECK(write(startup[1], &selected, sizeof(selected)) == (ssize_t)sizeof(selected));
            close(startup[1]);
            int result = capi_server_run(server);
            capi_server_free(server); capi_app_free(app); exit(result ? 1 : 0);
        }
        close(startup[1]); CHECK(read(startup[0], &port, sizeof(port)) == (ssize_t)sizeof(port)); close(startup[0]);
        int v6fd = net_connect_v6(port, 3); CHECK(v6fd >= 0);
        send_bytes(v6fd, request, strlen(request)); receive_response(v6fd, "hello", 5); close(v6fd);
        CHECK(kill(child, SIGTERM) == 0);
        CHECK(waitpid(child, &status, 0) == child); child = 0;
        CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    }
    capi_app_free(app);
    printf("network (%s): %u checks passed\n", capi_server_backend(), checks); return 0;
}
