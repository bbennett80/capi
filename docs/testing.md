# Testing, Verification & Fuzzing

`capi` is built to be testable at every layer: fast deterministic socket-free unit tests via `capi_dispatch`, real ephemeral-port loopback socket tests, AddressSanitizer/UndefinedBehaviorSanitizer, ThreadSanitizer, allocation fault injection, compile-time contract checks, and libFuzzer harnesses.

---

## 1. Socket-Free Tests With `capi_dispatch`

`capi_dispatch` executes the exact same HTTP/1 parser, segment trie, app/router middleware, handlers, `capi_defer` cleanups, error/finish callbacks, and response serializer as the live server — completely in-memory, with zero sockets or ports.

### Example: Reusable Socket-Free Test Helper

```c
#include <assert.h>
#include <capi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void assert_response(capi_app *app, const char *raw_req,
                            const char *expected_status,
                            const char *expected_substring) {
    capi_result res;
    int rc = capi_dispatch(app, raw_req, strlen(raw_req), &res);
    assert(rc == 1);
    assert(res.data != NULL && res.len > 0);

    /* capi_result.data is not NUL-terminated; copy or use memmem/bounds checks: */
    char *wire = malloc(res.len + 1);
    assert(wire != NULL);
    memcpy(wire, res.data, res.len);
    wire[res.len] = '\0';

    assert(strncmp(wire, expected_status, strlen(expected_status)) == 0);
    if (expected_substring) {
        assert(strstr(wire, expected_substring) != NULL);
    }

    free(wire);
    capi_result_free(&res);
}

static void hello(capi_ctx *ctx) {
    capi_str name;
    capi_input_result r = capi_query(ctx, "name", &name);
    if (r == CAPI_INPUT_NO_MEMORY) return;
    if (r < 0) { capi_text(ctx, 400, "bad query\n"); return; }
    if (r == CAPI_INPUT_MISSING) name = CAPI_STR("world");
    capi_json(ctx, 200, "{\"hello\":");
    capi_json_string(ctx, name);
    capi_write(ctx, "}", 1);
}

int main(void) {
    capi_app *app = capi_app_new();
    assert(app != NULL);
    assert(capi_route(app, CAPI_GET, "/hello", hello, NULL) == 0);

    /* Happy path */
    assert_response(app,
        "GET /hello?name=Ada%20Lovelace HTTP/1.1\r\nHost: test\r\n\r\n",
        "HTTP/1.1 200 OK\r\n",
        "{\"hello\":\"Ada Lovelace\"}");

    /* Malformed percent encoding */
    assert_response(app,
        "GET /hello?name=%ZZ HTTP/1.1\r\nHost: test\r\n\r\n",
        "HTTP/1.1 400 Bad Request\r\n",
        "bad query");

    /* Automatic 405 + Allow */
    assert_response(app,
        "POST /hello HTTP/1.1\r\nHost: test\r\nContent-Length: 0\r\n\r\n",
        "HTTP/1.1 405 Method Not Allowed\r\n",
        "Allow:");

    /* Incomplete request returns 0 */
    const char partial[] = "GET /hello HTTP/1.1\r\nHost: te";
    capi_result res;
    assert(capi_dispatch(app, partial, sizeof(partial) - 1, &res) == 0);
    capi_result_free(&res);

    capi_app_free(app);
    return 0;
}
```

> **Async note:** `capi_async_available` returns `false` inside `capi_dispatch`, so `capi_work_submit` returns `CAPI_WORK_UNAVAILABLE`. This lets socket-free tests verify your overload/503 fallback path, while end-to-end async flows should use a real loopback server on port 0.

---

## 2. Real-Socket Integration Tests (Ephemeral Port 0)

For testing live event-loop behavior (async workers, timeouts, partial writes, keep-alive, or shutdown), bind `.port = 0`, read the OS-assigned port with `capi_server_port(server)`, run `capi_server_run` on a background pthread, connect over `127.0.0.1`, then call `capi_server_stop(server)` and `pthread_join`:

```c
static void *server_thread(void *arg) {
    capi_server *srv = arg;
    int rc = capi_server_run(srv);
    assert(rc == 0);
    return NULL;
}

/* In test main(): */
capi_server *srv = capi_server_listen(app, (capi_server_options){
    .host = "127.0.0.1",
    .port = 0,
    .async_timeout_ms = 2000,
});
assert(srv != NULL);
uint16_t port = capi_server_port(srv);

pthread_t tid;
assert(pthread_create(&tid, NULL, server_thread, srv) == 0);

/* Connect to 127.0.0.1:port, send HTTP requests, assert responses... */
(void)port;

capi_server_stop(srv);
assert(pthread_join(tid, NULL) == 0);
capi_server_free(srv);
```

---

## 3. Built-In Test Suites

capi ships with test suites across every component (`tests/`):

| CTest Name | Source | Enabled When | Covers |
| --- | --- | --- | --- |
| `core` | `tests/test.c` | Always | HTTP/1 parsing, framing rejections, routing, middleware, input helpers, JSON escaping, response serialization |
| `routers` | `tests/router.c` | Always | Nested router snapshots, prefix joining, scoped middleware, multi-prefix reuse, atomic conflict rollback |
| `openapi` | `tests/openapi.c` | Always | Auto-discovery, OpenAPI 3.1.0 schema generation, router tags/security, Swagger UI escaping, custom URLs, freeze & rollback |
| `ergonomics` | `tests/ergonomics.c` | Always | JSON parser & writer, cookies/`Set-Cookie`, `u64`/`f64`/`bool` & decoded params, CORS, hardened static files (`304`/`206`/traversal), remote IP & server stats |
| `reliability` | `tests/reliability.c` | Always | Structured errors, first-error wins, `capi_on_finish`, arena budgets, `capi_*_i64`, live-app freeze, header limits |
| `allocation_faults` | `tests/faults.c` | Always | Injects `malloc`/`calloc`/`realloc` failures into a private test core to verify clean OOM handling & rollback |
| `compiler_contracts` | `tests/compile_checks.c` | GCC / Clang | Verifies `CAPI_NODISCARD` and `CAPI_PRINTF` accept valid usage and reject misuse |
| `network` | `tests/network.c` | Always | Ephemeral IPv4/IPv6 loopback sockets, keep-alive, pipelining, partial writes, timeouts, `max_connections`, stop/drain |
| `templates` | `tests/template.c` | `CAPI_WITH_TEMPLATES=ON` | Compilation, syntax, line/column errors, escaping, sections, loops, partials, depth/step budgets |
| `sqlite` | `tests/sqlite.c` | `CAPI_WITH_SQLITE=ON` | Open flags, `prepare`, `use`, text/blob bind & copy, transactions, rollback failure, contention |
| `notes` | `tests/notes.c` | SQLite + Templates | Fieldnotes persistence, HTML escaping, SQL-looking input, form validation, Origin rejection |
| `todo_web` | `tests/todo.c` | SQLite + Templates | Little list browser UI, filters, CRUD integration |
| `cli` | `tests/cli.cmake` + `tests/cli.c` | Tools + SQLite | Generates, builds (`-Werror`), and tests fresh SQLite CRUD projects (including paths with spaces) |
| `workers` | `tests/workers.c` | `CAPI_WITH_WORKERS=ON` | Saturation, concurrent producers, cancellation, socket reuse, queued-job skipping, init failures, shutdown |
| `async_sqlite` | `tests/async_sqlite.c` | Workers + SQLite + Examples | End-to-end process test against `capi_async_sqlite` |
| `git_hooks` | `tests/hooks.sh` | Tools + Git | Pre-commit hook installer and staged-snapshot checks |

Run individual suites with CTest:

```sh
make test
ctest --test-dir build -R '^routers$' --output-on-failure
ctest --test-dir build-extras -R '^cli$' --output-on-failure
```

---

## 4. Sanitizers & Local CI (`tools/check.sh`)

Run the full verification matrix locally without GitHub Actions:

```sh
make check        # full: release + sanitize + poll + core + thread-sanitize + fuzz
make check-quick  # quick: release + core
```

Or invoke `tools/check.sh` for a single phase:

```sh
./tools/check.sh release          # Release + all extras + installed consumer tests
./tools/check.sh sanitize         # Debug + ASan/UBSan + installed consumer tests
./tools/check.sh poll             # Release + forced poll backend + installed consumers
./tools/check.sh core             # Release core-only (SQLite3 & Threads lookup disabled)
./tools/check.sh thread-sanitize  # Debug + ThreadSanitizer (workers + templates, SQLite OFF)
./tools/check.sh fuzz             # 30s each of capi_fuzz and capi_template_fuzz
```

> **ASan vs. TSan:** AddressSanitizer (`CAPI_SANITIZE=ON`) and ThreadSanitizer (`CAPI_THREAD_SANITIZE=ON`) cannot be combined in one binary; CMake rejects that combination cleanly.

### Environment Variables for `tools/check.sh`

| Variable | Default | Notes |
| --- | --- | --- |
| `CAPI_CHECK_JOBS` | `2` | Parallel build jobs (`1..3600`) |
| `CAPI_FUZZ_SECONDS` | `30` | Seconds per libFuzzer target (`1..3600`) |
| `CAPI_CHECK_BUILD_ROOT` | `<repo>/build-check` | Build output directory |
| `CAPI_CHECK_CC` | `${CC:-cc}` | Compiler for ordinary phases (single executable path) |
| `CAPI_TSAN_CC` | `clang` | Compiler for `thread-sanitize` phase |
| `CAPI_FUZZ_CC` | Auto-probed (`clang`, Homebrew LLVM) | Clang binary with libFuzzer support |

### Opt-In Git Pre-Commit Hook

```sh
make hooks                                    # sets local core.hooksPath=.githooks
git config --local capi.preCommitMode quick   # optional: run quick mode on commit
CAPI_CHECK_MODE=full git commit               # one-off override
git config --local --unset core.hooksPath     # disable hook
```

The hook exports a frozen snapshot of your **staged index** into `build-pre-commit/source` without touching working tree files and writes logs to `build-pre-commit/last-run.log`.

---

## 5. Fuzzing With libFuzzer

Build and run the HTTP/input fuzzer (`tests/fuzz.c`) and template fuzzer (`tests/template_fuzz.c`) with a Clang toolchain that ships libFuzzer (such as Homebrew LLVM on macOS or Linux Clang):

```sh
CC=/opt/homebrew/opt/llvm/bin/clang cmake -S . -B build-fuzz -DCMAKE_BUILD_TYPE=Debug \
  -DCAPI_BUILD_FUZZER=ON -DCAPI_BUILD_TESTS=OFF \
  -DCAPI_BUILD_EXAMPLES=OFF -DCAPI_BUILD_TOOLS=OFF
cmake --build build-fuzz -j

mkdir -p build-fuzz/corpus build-fuzz/template-corpus
printf 'GET / HTTP/1.1\r\nHost: test\r\n\r\n' > build-fuzz/corpus/get
printf '{{#items}}<p>{{name}}</p>{{/items}}{{>card}}' > build-fuzz/template-corpus/view

./build-fuzz/capi_fuzz -max_total_time=60 -max_len=65536 -timeout=5 build-fuzz/corpus
./build-fuzz/capi_template_fuzz -max_total_time=60 -max_len=65536 -timeout=5 build-fuzz/template-corpus
```

- `capi_fuzz` initializes the app once and feeds arbitrary inputs through `capi_dispatch`, exercising HTTP parsing, query/form decoding, included-router middleware, and JSON string escaping under ASan + UBSan.
- `capi_template_fuzz` compiles arbitrary template sources and renders valid compilations with nested sections, lists, escaped values, and recursive partials.
