# capi Documentation

Welcome to the complete documentation for **capi 0.5.0** — a dependency-free C11 HTTP/1 web framework with optional SQLite, compiled HTML template, and bounded background worker libraries.

## Where to Start

Choose a path based on what you are building:

| Goal | Start Here |
| --- | --- |
| Build and run your first capi server | [Getting Started & Integration](getting-started.md) |
| Look up any function, struct, macro, or example in `<capi.h>` | [Core API Reference & Cookbook](api.md) |
| Add automatic OpenAPI 3.1 & interactive Swagger UI (`/docs`) | [OpenAPI 3.1 & Swagger UI](openapi.md) |
| Organize a larger app into modular route groups | [Reusable Routers](routers.md) |
| Scaffold a SQLite CRUD API from the command line | [CLI & Resource Generators](cli.md) or [Todo Web App Walkthrough](../examples/todo/README.md) |
| Store data in SQLite with request-scoped cleanup & transactions | [SQLite Integration](sqlite.md) |
| Render server-side HTML without a frontend build step | [Compiled HTML Templates](templates.md) or [Fieldnotes Example](../examples/notes/README.md) |
| Offload blocking database/filesystem/CPU work off the event loop | [Background Workers & Async](workers.md) |
| Add structured logging, error hooks, and arena budgets | [Reliability, Errors & Observability](reliability.md) |
| Deploy behind a reverse proxy and harden HTTP framing | [HTTP Behavior, Security & Operations](http.md) |
| Test handlers without sockets, run sanitizers, or fuzz | [Testing, Verification & Fuzzing](testing.md) |
| Benchmark endpoints and tune throughput/latency | [Performance & Benchmarking](performance.md) |
| Understand the event loop, arena, trie, and vectored I/O internals | [Architecture & Internals](architecture.md) |

## Complete Guide Index

### Foundations
- **[Getting Started & Integration](getting-started.md)** — Prerequisites, build options, CMake (`add_subdirectory` & `find_package`), `pkg-config`, direct `cc` builds, first server, graceful shutdown, and first test.
- **[Architecture & Internals](architecture.md)** — Module map (`src/*.c`, `extras/*.c`), request lifecycle flow, arena allocator, segment trie, reactor backends (`epoll`/`kqueue`/`poll`), vectored I/O, live-app freeze, and lock-free async completion queue.
- **[Core API Reference & Cookbook](api.md)** — Symbol-by-symbol reference and C11 examples for `<capi.h>`: lifecycle, limits, routing, middleware, state, arena/defer, string helpers, input decoding/parsing, response building, `capi_dispatch`, and server options.
- **[OpenAPI 3.1 & Swagger UI](openapi.md)** — FastAPI-inspired automatic route discovery, rich operation/parameter/body/response metadata (`<capi_openapi.h>`), router tags & security schemes, interactive Swagger UI at `/docs`, and offline `capi_openapi_json` export.
- **[Reusable Routers](routers.md)** — Modular `capi_router` groups, nested and parameterized prefixes, scoped middleware, snapshot semantics, atomic inclusion, and composition with CLI-generated resources.

### Optional Application Libraries
- **[SQLite Integration](sqlite.md)** — `<capi_sqlite.h>` (`capi::sqlite`): connection setup, `capi_sqlite_prepare` vs `capi_sqlite_use`, text/blob binding and copying, `DEFERRED`/`IMMEDIATE` transactions, rollback semantics, and lock contention.
- **[Compiled HTML Templates](templates.md)** — `<capi_template.h>` (`capi::templates`): compile-once templates, typed C data constructors (`CAPI_OBJECT_FROM`/`CAPI_LIST_FROM`), Mustache-inspired syntax, escaping, partials, and budgets.
- **[Background Workers & Async](workers.md)** — `<capi_workers.h>` (`capi::workers`) and `<capi_async.h>`: bounded POSIX thread pool, cooperative cancellation, per-worker `init`/`dispose` resources, pool stats, shutdown draining, and custom executor adapters.

### Tooling, Operations & Quality
- **[CLI & Resource Generators](cli.md)** — `capi new`, `capi generate resource`, `capi routes`, field types, generated CRUD routes, `resource_<name>_router`, manifest locking, and customization.
- **[HTTP Behavior, Security & Operations](http.md)** — Strict HTTP/1 framing rules, keep-alive and pipelining, timeouts, vectored I/O, `SIGPIPE`, security practices, reverse proxy configs, scaling, and graceful shutdown.
- **[Reliability, Errors & Observability](reliability.md)** — Compiler checks (`CAPI_NODISCARD`/`CAPI_PRINTF`), all 15 `capi_error_code` values, `capi_on_error`, `capi_on_finish` request reports, arena budgets, and version upgrade notes (0.3 → 0.4 → 0.5).
- **[Testing, Verification & Fuzzing](testing.md)** — Socket-free tests via `capi_dispatch`, real-socket integration tests, ASan/UBSan/TSan, allocation fault injection, `tools/check.sh`, pre-commit hooks, and libFuzzer harnesses.
- **[Performance & Benchmarking](performance.md)** — Hot-path design, `capi_bench` (IPv4/IPv6/dynamic buffers), `tools/measure.sh`, benchmark workloads, historical results, and tuning advice.

## Headers, Targets & Packages

| Component | Header(s) | CMake Option (Default) | CMake Target | pkg-config | External Dependencies |
| --- | --- | --- | --- | --- | --- |
| Core | `<capi.h>`, `<capi_openapi.h>`, `<capi_async.h>` | Always built | `capi::capi` | `capi` | None (POSIX + C11) |
| Templates | `<capi_template.h>` | `CAPI_WITH_TEMPLATES` (`ON`) | `capi::templates` | `capi-templates` | None |
| SQLite | `<capi_sqlite.h>` | `CAPI_WITH_SQLITE` (`OFF`) | `capi::sqlite` | `capi-sqlite` | SQLite3 ≥ 3.8.7 |
| Workers | `<capi_workers.h>` | `CAPI_WITH_WORKERS` (`OFF`) | `capi::workers` | `capi-workers` | POSIX Threads (`-pthread`) |

All optional targets link `capi::capi` publicly, so linking `capi::sqlite`, `capi::templates`, or `capi::workers` automatically brings in the core library and include paths.

## Bundled Examples

| Example | Source | Build Command | Demonstrates |
| --- | --- | --- | --- |
| Hello World | [`examples/hello.c`](../examples/hello.c) | `make` → `./build/capi_hello [port]` | Minimal server, `sigaction` + `_Atomic(capi_server *)` shutdown |
| JSON API | [`examples/api.c`](../examples/api.c) | `make` → `./build/capi_api` | Request IDs, `capi_on_finish`/`capi_on_error`, arena state, auth middleware, query decoding, JSON escaping, binary echo, custom 404 |
| Route Modules | [`examples/routers/`](../examples/routers/README.md) | `make` → `./build/capi_routers [port]` | Multi-file `capi_router`, nested groups, scoped auth middleware, multi-prefix reuse |
| OpenAPI & Swagger UI | [`examples/openapi.c`](../examples/openapi.c) | `make` → `./build/capi_openapi [port]` | Automatic OpenAPI 3.1.0 (`/openapi.json`), interactive Swagger UI (`/docs`), router tags & bearer auth |
| Background Work | [`examples/background.c`](../examples/background.c) | `make workers` → `./build-workers/capi_background [port]` | Bounded worker pool, cancellable blocking work, nonblocking `/health`, `503` overload |
| Async SQLite | [`examples/async_sqlite.c`](../examples/async_sqlite.c) | `make workers CMAKE_ARGS=-DCAPI_WITH_SQLITE=ON` → `./build-workers/capi_async_sqlite [db] [port]` | Per-worker SQLite connections via `init`/`dispose`, WAL setup, copied results |
| Fieldnotes | [`examples/notes/`](../examples/notes/README.md) | `make extras` → `./build-extras/capi_notes [db] [port] [views]` | Server-rendered HTML + SQLite, forms, transactions, partials, Origin check |
| Little list (Todo) | [`examples/todo/`](../examples/todo/README.md) | `make extras` → `./build-extras/capi_todo [db] [port]` | Full CLI-generated SQLite CRUD + browser web UI, filters, templates, vanilla CSS |

## Project Documents
- [Top-level README](../README.md)
- [Changelog](../CHANGELOG.md)
- [Contributing & Local CI](../CONTRIBUTING.md)
- [License (MIT)](../LICENSE)
