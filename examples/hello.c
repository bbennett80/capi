#define _POSIX_C_SOURCE 200809L
#include "capi.h"
#include <errno.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>

static _Atomic(capi_server *) active_server;
static void stop(int signal_number) {
    (void)signal_number;
    capi_server_stop(atomic_load_explicit(&active_server, memory_order_acquire));
}
static void install_signals(void (*handler)(int)) {
    struct sigaction action = {0};
    action.sa_handler = handler;
    sigemptyset(&action.sa_mask);
    sigaction(SIGINT, &action, NULL);
    sigaction(SIGTERM, &action, NULL);
}
static void hello(capi_ctx *ctx) { capi_text(ctx, 200, "Hello from capi!\n"); }

int main(int argc, char **argv) {
    unsigned long port = 8080;
    if (argc > 1) {
        char *end; errno = 0;
        port = strtoul(argv[1], &end, 10);
        if (errno || !*argv[1] || *end || port > 65535) { fputs("usage: capi_hello [port]\n", stderr); return 1; }
    }
    capi_app *app = capi_app_new();
    if (!app) return 1;
    if (capi_route(app, CAPI_GET, "/", hello, NULL)) goto fail;
    capi_server *server = capi_server_listen(app, (capi_server_options){.port = (uint16_t)port});
    if (!server) goto fail;
    atomic_store_explicit(&active_server, server, memory_order_release);
    install_signals(stop);
    printf("capi %s · http://127.0.0.1:%u · %s\n", CAPI_VERSION,
           (unsigned)capi_server_port(server), capi_server_backend());
    fflush(stdout);
    int result = capi_server_run(server);
    install_signals(SIG_DFL);
    atomic_store_explicit(&active_server, NULL, memory_order_release);
    capi_server_free(server); capi_app_free(app);
    return result ? 1 : 0;
fail:
    fprintf(stderr, "capi: %s\n", capi_app_error(app)); capi_app_free(app); return 1;
}
