# Multi-user support

Isolated per-user request identity, data directories, and SQLite databases for self-hosted revet apps.

## Overview

Three pieces work together:

1. **`<revet/multi_user.hpp>` (`web::user`)** — strict user id validation, middleware guards (`identify`, `require`, `require_owner`), request-scoped identity (`ScopedUser`, `current`), and per-user data directories.
2. **`<revet/db/sqlite_user_pools.hpp>` (`db::sqlite::UserPools`)** — bounded LRU cache of per-user SQLite connection pools with optional schema-init hooks and `0700` directory creation.
3. **`revet.toml` `per_user = true`** — codegen support for declaring per-user SQLite resources and generating `resources::<name>_pools()`.

## User identity (`web::user`)

### Valid user ids

`web::user::is_valid_id(id)` accepts only lowercase ASCII identifiers safe as path segments on both case-sensitive and case-insensitive filesystems:

- 1 to 64 ASCII characters (`k_max_id_len = 64`)
- Allowed characters: `a-z`, `0-9`, `.`, `_`, `-`
- Must start and end with `a-z` or `0-9`
- Rejects `..` anywhere in the id
- Rejects uppercase letters, `/`, `\`, spaces, control chars, null bytes, and non-ASCII bytes

### Owner resolution

`web::user::resolve_owner(spec)` resolves an optional owner spec:

| Input | Result |
|---|---|
| `""` | `""` (no owner) |
| `"env:VAR"` | Value of `VAR`, or `""` if unset/empty |
| `"alice"` | `"alice"` |
| Invalid non-empty id | Throws `std::invalid_argument` |

### Middleware guards

```cpp
auto route_guards() -> std::vector<web::Middleware> {
    return {web::user::require()};
}
```

| Factory | Missing user | Mismatched owner |
|---|---|---|
| `web::user::identify(opts)` | Calls `next()` with no user set | — |
| `web::user::require(opts)` | `opts.on_unauthenticated` or `401` | — |
| `web::user::require_owner(owner_spec, opts)` | `opts.on_unauthenticated` or `401` | `403` (also `403` if resolved owner is empty) |

For `/api/*` paths, default error responses (`400`, `401`, `403`) are JSON (`web::api::error`); other paths return `text/plain; charset=utf-8`.

### Resolution order

1. Existing user already set in `web::Context` (`web::user::current_opt()`)
2. `opts.resolver(req)` if set and returns a non-empty string
3. Authenticated API key principal's `.owner` (when `opts.accept_api_key_owner` is `true` and `.owner` is non-empty)
4. Reverse-proxy header (`opts.header`, default `"remote-user"`), matched case-insensitively **only if the socket peer is trusted**

If any step produces a non-empty invalid id, the guard responds with `400 Bad Request` instead of silently treating the request as anonymous.

### Proxy header trust model

Proxy headers are inspected only when `req.peer_ip` is trusted:

- Empty `req.peer_ip` fails closed unless `opts.allow_empty_peer_for_tests = true`.
- `opts.trust_loopback` (default `true`) accepts `127.0.0.0/8`, `::1` (including expanded forms), and IPv4-mapped `::ffff:127.0.0.0/8` (case-insensitive), with optional `[...]` brackets stripped.
- `opts.trust_configured_proxies` (default `true`) checks `web::rate_limit::trusted_proxies().contains(req.peer_ip)`.
- Headers from untrusted peers are ignored completely.

### Reading and scoping the current user

| Helper | Behavior |
|---|---|
| `web::user::current_opt()` | `std::optional<std::string_view>` for the active request user |
| `web::user::current()` | `std::string_view`, or throws `std::runtime_error` if unset |
| `web::user::ScopedUser(id)` | Non-copyable RAII guard that validates `id`, installs it, and restores the prior user on destruction |

In async (`web::Task<web::Response>`) handlers, capture `const std::string user(web::user::current());` before any `co_await` and pass it to `resources::db_for(user)` or `web::user::data_dir(user)`, since a coroutine may resume on another thread where the request `Context` is no longer active.

### Per-user data directories

```cpp
const auto dir = web::user::ensure_current_data_dir(web::data_dir(), "env:APP_OWNER");
```

| Helper | Path returned |
|---|---|
| `data_dir(user, base, owner)` | `base` if `owner` is non-empty and `user == owner`; else `base / "users" / user` |
| `ensure_data_dir(user, base, owner)` | Creates missing directories; sets `0700` on non-owner user dir (and `users/` if created) |
| `current_data_dir(base, owner)` | Same as `data_dir(current(), base, owner)` |
| `ensure_current_data_dir(base, owner)` | Same as `ensure_data_dir(current(), base, owner)` |

All directory helpers validate `user` and `owner` and throw `std::invalid_argument` on invalid ids.

## Per-user SQLite pools (`db::sqlite::UserPools`)

`db::sqlite::UserPools` keeps a bounded LRU cache of open `db::sqlite::Pool` instances, one SQLite database file per user.

```cpp
db::sqlite::UserPools pools{{
    .base_path = "data/app.db",
    .pool_size = 2,
    .max_open_pools = 32,
    .owner = "env:APP_OWNER",
}};
pools.set_init([](db::sqlite::Handle<db::Write>& h) {
    h.exec("CREATE TABLE IF NOT EXISTS notes (id INTEGER PRIMARY KEY, body TEXT)");
});

auto db = pools.current<db::Write>(); // uses web::user::current()
```

- When `owner` is configured and matches the user, the pool opens `base_path` directly (preserving single-user layouts).
- Every other user gets `<base_dir>/users/<user>/<filename>` inside `0700` directories.
- Concurrent first opens for the same user coalesce so the pool and `set_init` hook run once.
- When `open_pool_count()` exceeds `max_open_pools`, the least recently used pool is evicted from the cache.

| Method | Does |
|---|---|
| `set_init(fn)` | Registers a hook called once with `Handle<Write>&` when a user's pool is opened |
| `path_for(user)` | Returns the resolved database file path for `user` |
| `pool_for(user)` | Opens (or retrieves cached) `std::shared_ptr<Pool>` for `user` |
| `handle_for<Intent>(user)` | Returns `Handle<Intent>` for `user` (default `Read`) |
| `current<Intent>()` | Shortcut for `handle_for<Intent>(web::user::current())` |
| `evict(user)` / `evict_all()` | Drops cached pool entries |
| `list_users()` | Returns sorted user ids with existing database files |

## Configuration in `revet.toml`

Add `per_user = true` to a SQLite resource block:

```toml
[resources.app_db]
type = "sqlite"
path = "data/app.db"
per_user = true
pool_size = 2        # optional; default is 2 for per_user resources
max_open_pools = 32  # optional; default is 32
owner = "env:APP_OWNER" # optional; literal user id or "env:VAR"
```

- `per_user`, `max_open_pools`, and `owner` apply to `sqlite` resources only.
- `pool_size` and `max_open_pools` must be positive.
- Codegen emits `resources::<name>_pools()` returning `db::sqlite::UserPools&` (and `resources::db_pools()` when it is the default resource).

## Account menu & opt-in dev switcher

`web::user::account_menu(req, opts)` renders a zero-JS `<details>` account menu showing the active user, optional `switch_url` / `logout_url` controls, and—only when `REVET_DEV_USER_SWITCH=1` is set on a trusted peer—one-click switching between `opts.dev_users`.

```cpp
// site_init.cpp (registers nothing unless REVET_DEV_USER_SWITCH=1)
web::user::install_dev_switcher();

// header bar
web::user::account_menu(req, {
    .switch_url = "/login",
    .logout_url = "/logout",
    .dev_users = resources::db_pools().list_users(),
});
```

## Wiring example

```cpp
// site_init.cpp
void site_init() {
    resources::db_pools().set_init([](db::sqlite::Handle<db::Write>& h) {
        h.exec("CREATE TABLE IF NOT EXISTS items (id INTEGER PRIMARY KEY, title TEXT NOT NULL)");
    });
}

// app/routes/items.cpp
auto route_guards() -> std::vector<web::Middleware> {
    return {web::user::require()};
}

auto render_get(const web::Request&) -> web::Response {
    auto h = resources::db_pools().current<db::Read>();
    const auto dir = web::user::ensure_current_data_dir(web::data_dir(), "env:APP_OWNER");
    // read user's DB and files under dir
    return web::to_response(dir.string());
}
```
