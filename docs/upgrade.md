# Upgrading

How to move a project to a newer framework version.

## Framework upgrade (no breaking changes)

```bash
curl -fsSL https://raw.githubusercontent.com/joedzado/revet/main/install.sh | sh
# in your project:
revet upgrade           # regenerates per-project CMakeLists from the new template
revet clean
revet dev
```

`revet upgrade` syncs your project's `CMakeLists.txt` (which is a generated file, marked as such at the top) against the new template. Your `app/`, `revet.toml`, and `src/` are untouched.

## Breaking changes

Breaking changes between framework versions are listed in the CHANGELOG (when a CHANGELOG exists). Generally:

- **Codegen output changes** are caught at compile time — a renamed function in a generated header surfaces as an "undeclared identifier" error in your code. Fix the call site; recompile.
- **Runtime contract changes** (e.g. cookie format, route registration shape) are caught either at startup (`std::runtime_error` on init) or by the first failing request. Read the release notes for migration steps.

## 0.2 → 0.3

Nothing has to change: old apps build as they are. To take the new defaults:

- **Delete `src/main.cpp`, `src/error_handlers.hpp` and `src/logging_config.hpp`** if they are the template's copies (byte-identical in every app so far). The framework then supplies `main()`. `error_handlers.hpp` was never wired up; use `web::on_error_page()` for custom error pages.
- **Every `src/*.cpp` is now compiled.** A stray `.cpp` in `src/` that was silently ignored before will now build and link; delete it or fix it.
- **Route params are percent-decoded** and **`urls::` helpers percent-encode** their arguments. If an app decoded `req.params` itself or encoded before calling a `urls::` helper, drop that code, or values get decoded or encoded twice (`%2520`).
- **Asset routes send one `Content-Type`.** No action.
- Inline JS kept in C++ raw strings can move to `app/scripts/<name>.js` and load with `scripts::<name>_tag()`.

## 0.3 → 0.4

The CLI and codegen are now C++; revet itself no longer needs Python (Conan still does). Apps build as they are. Things to know:

- **`revet format` and `revet tidy` now change files.** Before, they changed nothing and still reported success. Run them on a clean working tree and review the diff.
- **`revet tidy` uses the project's `.clang-tidy`.** New projects get the framework's, which includes the `modernize-*` checks. `revet upgrade` doesn't touch it; to adopt it, copy `~/.revet/current/.clang-tidy` into the project.
- **`[[revet::export]]` accepts trailing return types** (`auto badge(html::Node) -> html::Node`), the form `revet tidy` rewrites to.
- **State fields typed `std::int64_t`, `std::uint32_t` and the other `std::` numeric types are now packed into the cookie.** Before, they were silently dropped.
- **CSS classes named after C++ keywords get a trailing underscore**: `.default` is `styles::default_`.
- **The logger is `web::log`.** `log::` still works in `app/routes` and on macOS. On Linux, glibc's math function `::log` takes that name at global scope, so code outside `app/routes` writes `web::log::`.
- **An invalid `port` in `revet.toml`** (not 1-65535) stops the CLI with an error naming it.

## 0.4 → 0.4.1 (adds `revet/auth`)

New: users, login sessions, passkeys, magic links and auth rate limits (see [auth.md](auth.md)). Apps that do not use it build as they are. If you ran an earlier build of the auth branch:

- **Refresh tokens changed format** to `<sid>.<gen>.<secret>.<mac>`. Tokens issued before the change stop working, so native-app sessions sign in again once.
- **Rotating `REVET_COOKIE_KEY` signs every device out**, because refresh tokens carry a MAC under a key derived from it.
- **`register_options` needs a live session.** A signed-out session with an unexpired access token can no longer add a passkey.
- **CBOR arrays and maps are capped at 256 entries**; a larger attestation is rejected.
- **`register_finish` must come from the caller that started the ceremony.** A client adding a passkey sends its bearer token to `register_finish` as well as `register_options`; one without a token can only finish a new-account ceremony. `register_finish` also checks an `Authorization` header the way `register_options` does: a stale or invalid bearer on a new-account finish is refused with 401, so clients should send no header until they hold a valid token. Library callers of `finish_registration` pass `Expect::user(id)` or `Expect::new_account()` (see [auth.md](auth.md)); the default `Expect::any()` accepts any challenge, as before.

## 0.4.1 → next (faster routing and static files)

Apps build as they are. Two things a handler sees have changed:

- **A file `serve_file` caches comes with an empty `body`.** Its bytes are sent from the cache; read them with `r.payload()`. To change the file before it is sent, copy it first: `r.body = r.payload();`, then edit `body`. A non-empty `body` is sent in place of the file. A status with no body (1xx, 204, 304) never sends the file. Only compressible files in the cache's size range are cached, so images still come with their bytes in `body`.
- **Route params are views into the request.** `req.params` reads as before, but a copy of it is only good while the request lives. To keep params past the request (a background job, a cache), take `req.params.owned()`. `web::find_route` still copies, as before.

## Cookie key behavior across upgrades

The framework uses `REVET_COOKIE_KEY` for AEAD on state cookies and the CSRF cookie. Upgrades **do not** rotate this key — old cookies remain valid. The same key produces the same ciphertext format across framework versions.

If a future version changes the cookie *format* (not the key), in-flight sessions / CSRF tokens will be invalidated. Plan for that like any logout-all event.

## Database schema

revet has no built-in migration runner. Your schema lives in `app/queries/*.sql` with `-- @revet:name: create_schema` (or similar) markers, executed once at app boot in `app/routes/site_init.cpp`. It is idempotent (`CREATE TABLE IF NOT EXISTS`), not versioned.

For real schema migrations across deploys, run a separate tool (`goose`, `dbmate`, or hand-rolled `psql -f migrations/N.sql`) **before** starting the new binary. The framework will not catch a binary/schema mismatch — it will just throw at first query that hits the wrong column.

## Project dependencies (Conan)

`revet upgrade` doesn't change `revet.toml [build.dependencies]`. To bump a dep:

```bash
revet add somepkg@newversion       # also pins in revet.lock
revet clean && revet dev
```

`revet.lock` should be committed alongside `revet.toml` so the team and CI install the exact same versions.

## Downgrading

Today the install script tracks `main` — there are no released versions to pin to (see [contributing.md → Release process](./contributing.md#release-process)). Downgrade is "git checkout an older revision of the framework, re-run `scripts/install_local.sh`."

When tagged releases exist, `install.sh --version vX.Y.Z` will be the supported path.
