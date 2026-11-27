#define _POSIX_C_SOURCE 200809L
#include "../include/capi.h"
#include "generate.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static const char main_source[] =
    "#define _POSIX_C_SOURCE 200809L\n"
    "#include <capi.h>\n#include <signal.h>\n#include <stdatomic.h>\n#include <stdio.h>\n\n"
    "static _Atomic(capi_server *) active_server;\n"
    "static void stop(int n) { (void)n; capi_server_stop(atomic_load_explicit(&active_server, memory_order_acquire)); }\n"
    "static void install_signals(void (*handler)(int)) {\n"
    "    struct sigaction action = {0};\n"
    "    action.sa_handler = handler;\n"
    "    sigemptyset(&action.sa_mask);\n"
    "    sigaction(SIGINT, &action, NULL);\n"
    "    sigaction(SIGTERM, &action, NULL);\n"
    "}\n"
    "static void hello(capi_ctx *ctx) { capi_json(ctx, 200, \"{\\\"hello\\\":\\\"world\\\"}\"); }\n\n"
    "int main(void) {\n"
    "    capi_app *app = capi_app_new();\n"
    "    if (!app) return 1;\n"
    "    if (capi_route(app, CAPI_GET, \"/\", hello, NULL)) goto fail;\n"
    "    capi_server *server = capi_server_listen(app, (capi_server_options){.port = 8080});\n"
    "    if (!server) goto fail;\n"
    "    atomic_store_explicit(&active_server, server, memory_order_release);\n"
    "    install_signals(stop);\n"
    "    puts(\"Listening on http://127.0.0.1:8080\");\n"
    "    int result = capi_server_run(server);\n"
    "    install_signals(SIG_DFL);\n"
    "    atomic_store_explicit(&active_server, NULL, memory_order_release);\n"
    "    capi_server_free(server); capi_app_free(app);\n"
    "    return result ? 1 : 0;\n"
    "fail:\n"
    "    fprintf(stderr, \"capi: %s\\n\", capi_app_error(app));\n"
    "    capi_app_free(app); return 1;\n}\n";
static const char cmake_source[] =
    "cmake_minimum_required(VERSION 3.16)\nproject(my_capi_app LANGUAGES C)\n"
    "set(CMAKE_C_STANDARD 11)\nset(CMAKE_C_STANDARD_REQUIRED ON)\n"
    "find_package(capi 0.5 CONFIG REQUIRED)\nadd_executable(app main.c)\n"
    "target_link_libraries(app PRIVATE capi::capi)\n";
static int write_file(const char *directory, const char *name, const char *contents) {
    size_t len = strlen(directory) + strlen(name) + 2;
    char *path = malloc(len);
    if (!path) return -1;
    snprintf(path, len, "%s/%s", directory, name);
    FILE *file = fopen(path, "wx");
    if (!file) { free(path); return -1; }
    int result = fputs(contents, file) == EOF ? -1 : 0;
    if (fclose(file)) result = -1;
    free(path); return result;
}
int main(int argc, char **argv) {
    if (argc == 2 && (!strcmp(argv[1], "--version") || !strcmp(argv[1], "-v"))) { puts("capi " CAPI_VERSION); return 0; }
    if (argc >= 2 && (!strcmp(argv[1], "generate") || !strcmp(argv[1], "g"))) return cli_generate(argc - 2, argv + 2);
    if (argc == 2 && !strcmp(argv[1], "routes")) return cli_routes();
    const char *new_dir = NULL;
    bool use_sqlite = false;
    if (argc >= 3 && argc <= 4 && !strcmp(argv[1], "new")) {
        for (int i = 2; i < argc; ++i) {
            if (!strcmp(argv[i], "--sqlite") && !use_sqlite) use_sqlite = true;
            else if (!new_dir && argv[i][0] != '-') new_dir = argv[i];
            else { new_dir = NULL; break; }
        }
    }
    if (new_dir && use_sqlite) return cli_new_sqlite(new_dir);
    if (!new_dir) {
        FILE *output = argc == 2 && (!strcmp(argv[1], "--help") || !strcmp(argv[1], "-h") || !strcmp(argv[1], "help")) ? stdout : stderr;
        fputs("usage: capi new <directory> [--sqlite]\n"
              "       capi generate resource <plural_name> <field[:type]>... [--dry-run]\n"
              "       capi g resource <plural_name> <field[:type]>...\n"
              "       capi routes\n       capi --version\n\n"
              "Field types: string (default), text, integer, boolean.\n"
              "Generators run inside a project created with --sqlite.\n", output);
        return output == stdout ? 0 : 1;
    }
    if (mkdir(new_dir, 0755)) { fprintf(stderr, "capi: cannot create %s: %s\n", new_dir, strerror(errno)); return 1; }
    if (write_file(new_dir, "main.c", main_source) || write_file(new_dir, "CMakeLists.txt", cmake_source) ||
        write_file(new_dir, ".gitignore", "/build/\n") ||
        write_file(new_dir, "README.md", "# My capi app\n\nInstall capi, then:\n\n```sh\ncmake -S . -B build\ncmake --build build\n./build/app\n```\n")) {
        fprintf(stderr, "capi: could not write project: %s (partial project left at %s)\n", strerror(errno), new_dir); return 1;
    }
    printf("Created %s\n\nWith capi installed:\n  cmake -S %s -B %s/build\n  cmake --build %s/build\n  %s/build/app\n",
           new_dir, new_dir, new_dir, new_dir, new_dir);
    return 0;
}
