#define _POSIX_C_SOURCE 200809L
#include "app.h"
#include <errno.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>

#ifndef CAPI_NOTES_VIEW_DIR
#define CAPI_NOTES_VIEW_DIR "examples/notes/views"
#endif

static _Atomic(capi_server *) active_server;
static void stop(int n) { (void)n; capi_server_stop(atomic_load_explicit(&active_server, memory_order_acquire)); }
static void install_signals(void (*handler)(int)) {
    struct sigaction action = {0};
    action.sa_handler = handler;
    sigemptyset(&action.sa_mask);
    sigaction(SIGINT, &action, NULL);
    sigaction(SIGTERM, &action, NULL);
}

int main(int argc, char **argv) {
    if (argc > 4) { fputs("usage: capi_notes [database] [port] [view-directory]\n", stderr); return 1; }
    unsigned long port = 8080;
    if (argc > 2) {
        char *end; errno = 0; port = strtoul(argv[2], &end, 10);
        if (errno || !*argv[2] || *end || port > 65535) { fputs("invalid port\n", stderr); return 1; }
    }
    char error[256];
    notes_app *notes = notes_open(argc > 1 ? argv[1] : "notes.db", argc > 3 ? argv[3] : CAPI_NOTES_VIEW_DIR, error, sizeof(error));
    if (!notes) { fprintf(stderr, "notes: %s\n", error); return 1; }
    capi_server *server = capi_server_listen(notes_http(notes), (capi_server_options){.port = (uint16_t)port});
    if (!server) { fprintf(stderr, "notes: %s\n", capi_app_error(notes_http(notes))); notes_close(notes); return 1; }
    char origin[128]; snprintf(origin, sizeof(origin), "http://127.0.0.1:%u", (unsigned)capi_server_port(server));
    notes_origin(notes, origin);
    atomic_store_explicit(&active_server, server, memory_order_release);
    install_signals(stop);
    printf("Fieldnotes · %s · %s\n", origin, capi_server_backend()); fflush(stdout);
    int result = capi_server_run(server);
    install_signals(SIG_DFL);
    atomic_store_explicit(&active_server, NULL, memory_order_release);
    capi_server_free(server); notes_close(notes); return result ? 1 : 0;
}
