# Getting Started & Integration

This guide walks through installing prerequisites, building `capi`, integrating it into your own C11 project, writing a complete server with graceful shutdown, and running your first socket-free test.

## Prerequisites

- **Operating system:** POSIX system (Linux uses `epoll`, macOS and FreeBSD/OpenBSD/NetBSD on 64-bit use `kqueue`, other POSIX systems use `poll`).
- **Compiler:** C11 compiler (`cc`, GCC, or Clang). C11 atomics (`<stdatomic.h>`) are required.
- **Build system:** CMake 3.16+ (optional if compiling `src/*.c` directly).
- **Optional dependencies:**
  - **SQLite3 ≥ 3.8.7** development headers/libraries (only when `-DCAPI_WITH_SQLITE=ON`; included in the macOS SDK, `libsqlite3-dev` on Debian/Ubuntu).
  - **POSIX threads** (only when `-DCAPI_WITH_WORKERS=ON`).
  - **Clang with libFuzzer** (only when `-DCAPI_BUILD_FUZZER=ON`).

## Quick Build From Source

Clone the repository and build/test the core library and examples:

```sh
make test
./build/capi_hello
```

In another terminal:

```sh
curl -i http://127.0.0.1:8080/
```

Common `Makefile` shortcuts:

```sh
make                 # Release build of core, templates, tools, core examples
make test            # Build + run core, router, reliability, fault, template, and network tests
make extras          # Release build + tests with SQLite, templates, notes, todo, and CLI
make workers         # Release build + tests with worker pool and capi_background
make workers CMAKE_ARGS=-DCAPI_WITH_SQLITE=ON  # Also builds capi_async_sqlite
make poll            # Debug build forced onto the portable poll backend
make sanitize        # Debug build with AddressSanitizer + UndefinedBehaviorSanitizer
make thread-sanitize # Debug build with ThreadSanitizer + workers
make check-quick     # Local CI quick mode (Release + core-only + installed consumers)
make check           # Full local CI (Release, ASan/UBSan, poll, core, TSan, fuzzers)
make clean           # Remove standard build directories
```

## CMake Build Options

All options are configured with `-D<OPTION>=ON|OFF`:

| Option | Default | Effect |
| --- | --- | --- |
| `CAPI_BUILD_EXAMPLES` | `ON` | Build example executables matching enabled components |
| `CAPI_BUILD_TESTS` | `ON` | Register and build CTest suites |
| `CAPI_BUILD_TOOLS` | `ON` | Build `capi` CLI, `capi_bench`, `capi_perf_report` (and `capi_perf_server` if SQLite + templates are ON) |
| `CAPI_WITH_TEMPLATES` | `ON` | Build `capi::templates` (`libcapi_templates`) |
| `CAPI_WITH_SQLITE` | `OFF` | Build `capi::sqlite` (`libcapi_sqlite`, requires SQLite3 ≥ 3.8.7) |
| `CAPI_WITH_WORKERS` | `OFF` | Build `capi::workers` (`libcapi_workers`, requires `Threads`) |
| `CAPI_FORCE_POLL` | `OFF` | Force `poll` reactor backend instead of `epoll`/`kqueue` |
| `CAPI_SANITIZE` | `OFF` | Enable `-fsanitize=address,undefined -fno-omit-frame-pointer` |
| `CAPI_THREAD_SANITIZE` | `OFF` | Enable `-fsanitize=thread -fno-omit-frame-pointer` (incompatible with `CAPI_SANITIZE` and `CAPI_BUILD_FUZZER`) |
| `CAPI_BUILD_FUZZER` | `OFF` | Build libFuzzer targets `capi_fuzz` and `capi_template_fuzz` (Clang only) |
| `BUILD_SHARED_LIBS` | `OFF` | Standard CMake option; builds shared libraries with `VERSION 0.5.0` and `SOVERSION 0.5` |

## Integrating capi Into Your Project

### Option 1: Install and Use `find_package` (CMake)

Install capi into a user-owned prefix (no `sudo` required):

```sh
cmake -S . -B build-install -DCMAKE_BUILD_TYPE=Release \
  -DCAPI_WITH_SQLITE=ON \
  -DCAPI_WITH_TEMPLATES=ON \
  -DCAPI_WITH_WORKERS=ON \
  -DCMAKE_INSTALL_PREFIX="$HOME/.local"
cmake --build build-install -j
cmake --install build-install
```

This installs headers (`capi.h`, `capi_async.h`, and headers for enabled extras), libraries, CMake config files (`lib/cmake/capi/`), `pkg-config` `.pc` files (`lib/pkgconfig/`), and the `capi` CLI (`bin/capi` when `CAPI_BUILD_TOOLS=ON`).

In your project's `CMakeLists.txt`:

```cmake
cmake_minimum_required(VERSION 3.16)
project(my_service LANGUAGES C)

# Core only:
find_package(capi 0.5 CONFIG REQUIRED)

# Or request only the optional components you need:
# find_package(capi 0.5 CONFIG REQUIRED COMPONENTS sqlite templates workers)

add_executable(my_service main.c)
target_link_libraries(my_service PRIVATE capi::capi)
# Optional targets link capi::capi transitively:
# target_link_libraries(my_service PRIVATE capi::sqlite capi::templates capi::workers)
```

Configure and build:

```sh
cmake -S . -B build -DCMAKE_PREFIX_PATH="$HOME/.local"
cmake --build build -j
```

> **Component isolation:** A core-only `find_package(capi 0.5 CONFIG REQUIRED)` does not search for SQLite or Threads and does not expose `capi::sqlite`, `capi::templates`, or `capi::workers`.

### Option 2: Vendor via `add_subdirectory` (CMake)

Place a copy or Git submodule of capi in `vendor/capi`:

```cmake
cmake_minimum_required(VERSION 3.16)
project(my_service LANGUAGES C)

set(CAPI_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(CAPI_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(CAPI_BUILD_TOOLS OFF CACHE BOOL "" FORCE)
# Enable optional components as needed:
# set(CAPI_WITH_SQLITE ON CACHE BOOL "" FORCE)
# set(CAPI_WITH_WORKERS ON CACHE BOOL "" FORCE)

add_subdirectory(vendor/capi)

add_executable(my_service main.c)
target_link_libraries(my_service PRIVATE capi::capi)
```

### Option 3: Use `pkg-config`

After installing to `$HOME/.local`:

```sh
export PKG_CONFIG_PATH="$HOME/.local/lib/pkgconfig:${PKG_CONFIG_PATH:-}"

# Core only:
cc -std=c11 -O2 main.c $(pkg-config --cflags --libs capi) -o my_service

# With SQLite and templates:
cc -std=c11 -O2 main.c $(pkg-config --cflags --libs capi-sqlite capi-templates) -o my_service

# With workers (includes -pthread):
cc -std=c11 -O2 main.c $(pkg-config --cflags --libs capi-workers) -o my_service
```

### Option 4: Compile Directly Without CMake

Because the core has zero external dependencies, you can compile it directly with your C11 compiler:

```sh
# Core only:
cc -std=c11 -O2 -Iinclude src/*.c main.c -o my_service

# Core + templates:
cc -std=c11 -O2 -Iinclude src/*.c extras/template.c main.c -o my_service

# Core + SQLite:
cc -std=c11 -O2 -Iinclude src/*.c extras/sqlite.c main.c -lsqlite3 -o my_service

# Core + workers:
cc -std=c11 -O2 -pthread -Iinclude src/*.c extras/workers.c main.c -o my_service
```

Force the portable `poll` backend directly with `-DCAPI_FORCE_POLL=1`.

### Option 5: Scaffold With the `capi` CLI

Once installed, scaffold a core-only or SQLite CRUD project in seconds:

```sh
# Core-only starter:
"$HOME/.local/bin/capi" new my-service

# SQLite CRUD project:
"$HOME/.local/bin/capi" new my-api --sqlite
cd my-api
"$HOME/.local/bin/capi" generate resource items name:string count:integer
```

See the [CLI guide](cli.md) for the full generator reference.

## Your First Complete Application

Here is a self-contained service demonstrating routes, path parameters, query decoding, middleware, structured observability, and safe POSIX signal shutdown:

```c
#define _POSIX_C_SOURCE 200809L
#include <capi.h>
#include <inttypes.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>

static _Atomic(capi_server *) active_server;

static void handle_signal(int sig) {
    (void)sig;
    /* capi_server_stop is async-signal-safe and NULL-safe. */
    capi_server_stop(atomic_load_explicit(&active_server, memory_order_acquire));
}

static void install_signals(void (*fn)(int)) {
    struct sigaction sa = {0};
    sa.sa_handler = fn;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
}

static void common_headers(capi_ctx *ctx) {
    capi_set_header(ctx, "X-Content-Type-Options", "nosniff");
    capi_next(ctx);
}

static void on_error(uint64_t id, const capi_error *err, void *data) {
    (void)data;
    fprintf(stderr, "[%" PRIu64 "] error %s in %s: %s\n",
            id, capi_error_name(err->code), err->operation, err->message);
}

static void on_finish(const capi_request_report *r, void *data) {
    (void)data;
    fprintf(stderr, "[%" PRIu64 "] %.*s %.*s -> %d %s (%" PRIu64 " ms, %zu B)\n",
            r->id,
            (int)r->method.len, r->method.data ? r->method.data : "",
            (int)r->path.len, r->path.data ? r->path.data : "",
            r->status, capi_outcome_name(r->outcome),
            r->duration_ms, r->bytes_sent);
}

static void greet(capi_ctx *ctx) {
    capi_str name = CAPI_STR("world");
    capi_str query_name;
    capi_input_result rc = capi_query(ctx, "name", &query_name);
    if (rc == CAPI_INPUT_NO_MEMORY) return; /* response already marked 500 */
    if (rc < 0) {
        capi_json(ctx, 400, "{\"error\":\"invalid query encoding\"}");
        return;
    }
    if (rc == CAPI_INPUT_FOUND) name = query_name;

    capi_json(ctx, 200, "{\"hello\":");
    capi_json_string(ctx, name);
    capi_write(ctx, "}", 1);
}

static void get_item(capi_ctx *ctx) {
    int64_t id = 0;
    if (capi_param_i64(ctx, "id", 1, INT64_MAX, &id) != CAPI_INPUT_FOUND) {
        capi_json(ctx, 400, "{\"error\":\"id must be a positive integer\"}");
        return;
    }
    capi_json(ctx, 200, "");
    capi_printf(ctx, "{\"id\":%" PRId64 ",\"request_id\":%" PRIu64 "}",
                id, capi_request_id(ctx));
}

int main(void) {
    capi_app *app = capi_app_new();
    if (!app) return 1;

    capi_on_error(app, on_error, NULL);
    capi_on_finish(app, on_finish, NULL);

    capi_limits limits = capi_limits_default();
    limits.max_body_bytes = 256 * 1024;
    if (capi_app_limits(app, limits) ||
        capi_use(app, "/", common_headers, NULL) ||
        capi_route(app, CAPI_GET, "/hello", greet, NULL) ||
        capi_route(app, CAPI_GET, "/items/:id", get_item, NULL)) {
        fprintf(stderr, "setup failed: %s\n", capi_app_error(app));
        capi_app_free(app);
        return 1;
    }

    capi_server *server = capi_server_listen(app, (capi_server_options){
        .host = "127.0.0.1",
        .port = 8080,
    });
    if (!server) {
        fprintf(stderr, "listen failed: %s\n", capi_app_error(app));
        capi_app_free(app);
        return 1;
    }

    atomic_store_explicit(&active_server, server, memory_order_release);
    install_signals(handle_signal);

    printf("Listening on http://127.0.0.1:%u (%s)\n",
           (unsigned)capi_server_port(server), capi_server_backend());
    fflush(stdout);

    int rc = capi_server_run(server);
    if (rc != 0) {
        fprintf(stderr, "server error: %s\n", capi_server_error(server));
    }

    install_signals(SIG_DFL);
    atomic_store_explicit(&active_server, NULL, memory_order_release);
    capi_server_free(server);
    capi_app_free(app);
    return rc ? 1 : 0;
}
```

Test it with `curl`:

```sh
curl 'http://127.0.0.1:8080/hello?name=Ada%20Lovelace'
# {"hello":"Ada Lovelace"}

curl http://127.0.0.1:8080/items/42
# {"id":42,"request_id":2}

curl -i http://127.0.0.1:8080/items/abc
# HTTP/1.1 400 Bad Request ... {"error":"id must be a positive integer"}
```

## Your First Socket-Free Test

You can test the same `capi_app` without opening a socket using `capi_dispatch`:

```c
#include <assert.h>
#include <capi.h>
#include <string.h>

static void test_greet(capi_app *app) {
    const char req[] = "GET /hello?name=Grace HTTP/1.1\r\nHost: test\r\n\r\n";
    capi_result res;
    int parsed = capi_dispatch(app, req, sizeof(req) - 1, &res);
    assert(parsed == 1);
    assert(res.consumed == sizeof(req) - 1);
    assert(strstr(res.data, "HTTP/1.1 200 OK\r\n") != NULL);
    assert(strstr(res.data, "{\"hello\":\"Grace\"}") != NULL);
    capi_result_free(&res);
}
```

See the [Testing Guide](testing.md) for complete unit and integration test patterns.

## Next Steps

- Read the [Core API Reference & Cookbook](api.md) for every function and pattern in `<capi.h>`.
- Split larger services with [Reusable Routers](routers.md).
- Explore [SQLite](sqlite.md), [Compiled HTML Templates](templates.md), and [Background Workers](workers.md).
- Review [Architecture & Internals](architecture.md) to understand how capi manages memory and I/O.
