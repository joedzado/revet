# Configuration

revet apps are configured in three places:

1. **`revet.toml`** — declarative project config: name, port, resources, uploads, logging.
2. **Environment variables** — secrets, deploy-time flags, log level override.
3. **`web::config::*` / CLI flags** — runtime overrides for the binary.

## `revet.toml`

```toml
name = "myapp"           # required; binary identity + cookie scope
port = 8080              # default 8080; overridden by --port / web::config
max_body = "64MB"        # largest request body read, default 64 MiB; "512KB", "1GB" or bytes
data_dir = "data"        # web::data_dir(); REVET_DATA_DIR and --data-dir override

# Logging
[logging]
enabled = true           # set false to disable all log output
level    = "info"        # debug | info | warn | error  (overridden by LOG_LEVEL env)

# File uploads — declare one block per bucket
[uploads.files]
# incoming  = "uploads/files/incoming"   # defaulted; auto-created at build, mode 0700
# validated = "uploads/files/validated"  # defaulted; auto-created at build, mode 0750
# max_bytes = 10485760                   # default 10 MiB

# Databases — declare one [resources.<name>] block per pool
[resources.users_db]
type      = "sqlite"     # "sqlite" or "postgres"
# engine  = "sqlite"     # sqlite only: "sqlite" (default), "libsql" or "turso"; see SQLite engine
path      = "build/data/users.db"   # sqlite only
pool_size = 4

[resources.events_db]
type = "postgres"
url  = "env:DATABASE_URL"   # `env:NAME` reads the value from environment

# External Conan dependencies — auto-installed by `revet build`
[build.dependencies]
# zlib = "1.3.1"
# nlohmann_json = "3.11.3"

# Postgres on the same machine: connect through its Unix socket, not 127.0.0.1. A lookup takes
# half the time (10 µs vs 22 µs measured), e.g. DATABASE_URL=postgresql:///myapp?host=/tmp

# Pinning htmx (vendored into the binary)
[htmx]
# version = "2.0.4"        # default tracks the framework's bundled htmx

# Per-toggle defaults (gen_toggles)
[toggles]
# default_dark_mode = true
```

## Environment variables

| Variable | Read by | Effect | Required in prod |
|---|---|---|---|
| `REVET_COOKIE_KEY` | `crypto.hpp` | 64-char hex (32 bytes) AEAD key for state + CSRF cookies. Without it, derives a key from `hostname()` — fine for dev, never for prod. | **Yes** |
| `REVET_FORCE_SECURE_COOKIES` | `web.hpp` | When `=1`, all `Set-Cookie` headers include the `Secure` attribute. Off by default for localhost dev. | **Yes** (when serving HTTPS) |
| `REVET_DATA_DIR` | `web.hpp` | `web::data_dir()`. Overrides `revet.toml data_dir`; `--data-dir` overrides this. | No |
| `REVET_MAX_BODY` | `web.hpp` | Largest request body in bytes or with a binary unit (`64MB`, `1GB`). Overrides `revet.toml max_body`. Bigger bodies get 413. | No |
| `LOG_LEVEL` | `log.hpp` | Overrides `revet.toml [logging].level`. Values: `debug`, `info`, `warn`, `error`. | No |
| `DATABASE_URL` (or any name you reference) | `db/postgres.hpp` via `url = "env:DATABASE_URL"` | Resolves the postgres connection string at startup. | If using postgres |
| `REVET_PG_PREPARE` | `db/postgres.hpp` | `0` sends each statement unprepared. By default a statement with arguments is prepared once per connection and then run by name (1.3-1.7x). Set `0` behind a pooler that drops session state, such as PgBouncer in transaction mode before 1.21. | No |
| `API_KEY` (or any name) | User code via `bearer_static(std::getenv("API_KEY") ?: "")` | Whatever your API guard reads. | If using API auth |

## SQLite engine

`db::sqlite` runs on any library that exports the SQLite C API. `engine` on a sqlite resource picks it:

| `engine` | Library | Where it comes from |
|---|---|---|
| `sqlite` (default) | SQLite 3.55, bundled | `vendor/sqlite`, built with the framework (`-DREVET_SQLITE_SYSTEM=ON`: the system library) |
| `libsql` | [libSQL](https://github.com/tursodatabase/libsql), a fork of SQLite | `scripts/build_sqlite_engine.sh libsql` |
| `turso` | [Turso](https://github.com/tursodatabase/turso), a rewrite of SQLite | `scripts/build_sqlite_engine.sh turso` (needs `cargo`) |

```toml
[resources.users_db]
type   = "sqlite"
engine = "turso"
path   = "build/data/users.db"
```

- The engines export the same symbols, so a binary links one of them: every sqlite resource in an app names the same engine. `gen_resources` rejects a mix, an unknown name, and `engine` on a postgres resource.
- `scripts/build_sqlite_engine.sh <engine> [prefix]` fetches and builds an engine into `~/.revet/engines/<engine>` (`lib/`, and `include/sqlite3.h` for libsql). Builds look there; `REVET_SQLITE_ENGINE_DIR` (environment or `-D`) names another prefix, and `-DREVET_SQLITE_ENGINE_LINK=...` adds libraries a custom build needs.
- `-DREVET_SQLITE_ENGINE=<engine>` overrides `revet.toml` for one build tree, to build the same app once per engine.
- Engine `sqlite` is the bundled SQLite 3.55 with stock defaults and limits (except fast `secure_delete` and 500000 bound parameters), plus FTS3/4/5, R*Tree, math, percentile and dbstat. Every build links exactly it: `tests/test_sqlite_driver.cpp` fails on a mismatched library and the pool logs `SQLite <version> (bundled)` at startup. `-DREVET_SQLITE_SYSTEM=ON` opts into the system library instead (with a CMake warning). App builds link the copy the framework install put in `prebuilt/`. Speed: [performance.md](performance.md#sqlite).
- Code is the same on every engine. `db::sqlite::engine()` and `db::sqlite::engine_version()` report what the binary linked.
- Turso covers part of SQLite's SQL and C API. Run the app's tests on it before switching, and keep a file written by one engine with that engine until a round trip has been tested.

`scripts/sqlite_ab.sh` in the framework checkout builds the sqlite tests and `sqlite_torture` once per engine and prints the results side by side; see [contributing.md](contributing.md#tests).

## CLI flags and `web::config`

```cpp
int main(int argc, char** argv) {
    web::init(argc, argv);                 // parses --port / --request-threads / --io-threads
    web::config::secure_cookies(true);     // optional override
    web::listen(routes::all());
}
```

| Flag | Programmatic | Default | Notes |
|---|---|---|---|
| `--port N` / `-p N` | `ServerConfig.port` | 8080 (or `revet.toml`) | TCP listen port |
| `--request-threads N` | `ServerConfig.request_threads` | `hardware_concurrency()` (number of logical CPU cores — e.g. 10 on an M1 Pro) | CPU-bound work — route handlers, codegen wrappers. Don't oversubscribe past cores. |
| `--io-threads N` | `ServerConfig.io_threads` | `4 × hardware_concurrency()` | I/O-bound work — `co_await http::get`, `async_query/async_exec`, etc. Bumped for high-fan-out outbound HTTP. |
| `--data-dir DIR` | `web::config::data_dir(path)` | `data` (or `revet.toml` / env) | Where the app keeps its files: `web::data_dir()`. |
| `--max-body SIZE` | `web::config::max_body_bytes(size_t)` | 64 MiB (or `revet.toml` / env) | Request bodies are buffered in memory, so this bounds memory per request. Over the limit → 413. |
| — | `web::config::secure_cookies(bool)` | `false` (or env) | See above. |
| — | `web::config::file_cache_bytes(size_t)` | 64 MiB | Memory `serve_file` may use to keep compressible files (1 KiB to 1 MiB each) with their gzip form, so a repeat request skips the read and the compression. A file is read again when its size or modification time changes. `0` turns it off. |

## Precedence

For any setting that has multiple sources, later layers override earlier ones:

```
revet.toml  <  environment variable  <  web::config:: setter  <  CLI flag
```

So `LOG_LEVEL=debug ./revet` beats `[logging] level = "info"`; `./revet --port 9000` beats both env and toml.

## Tuning `request_threads` / `io_threads`

- **`request_threads`** is the size of the main worker pool. One CPU core per thread is the right starting point. Going higher only helps when route handlers spend time blocked on something the OS can't tell about (rare in revet — coroutines move work to `io_threads`).
- **`io_threads`** runs anything you `co_await`. Outbound HTTP, async DB queries, SSE detached threads. The default (4× cores) is sized for moderate fan-out; if you proxy heavily to slow upstreams, raise it. Watch for `EMFILE` (too many file descriptors) — that's the real ceiling.
- Profile before tuning. `revet dev --profile` records a flame graph via samply; `revet_perf flame --pid <pid>` samples a running app with no setup ([performance.md](performance.md)).
