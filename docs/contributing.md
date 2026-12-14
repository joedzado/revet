# Contributing

How to set up, test, and ship changes against the framework itself (not an app built on it).

## Setup

```bash
git clone https://github.com/joedzado/revet ~/revet
cd ~/revet
bash scripts/install_deps.sh        # cmake, conan, ninja, sqlite and optional tools
./install.sh       # populate ~/.revet/current and install /usr/local/bin/revet
```

Verify:

```bash
revet --version          # → whatever VERSION says
ctest --test-dir build    # full suite — should be all green
```

## Dev loop

Edits to framework source (`include/revet/`, `src/`, `cmake/codegen/gen_*.cpp`, etc.) do **not** appear in `revet dev` of a test app until you re-run:

```bash
./install.sh
```

That copies the source tree to `~/.revet/current/`. There is no live-reload across this boundary.

If you're iterating very heavily on framework code, point a test app's `CMakeLists.txt` `FRAMEWORK_DIR` at your source repo directly. Don't commit that change.

## Tests

```bash
rm -rf build             # blow away build dir
cmake --build build && ctest --test-dir build   # run the C++ (Catch2) suite
```

Run a single C++ test:

```bash
ctest --test-dir build --output-on-failure -R test_csrf
# or run the binary directly:
build/test_csrf
```

Codegen golden test and CLI tests:

```bash
ctest --test-dir build -R codegen   # see docs/codegen.md#tests
ctest --test-dir build -R cli       # test_cli (helpers) and cli (end to end)
```

ASan + UBSan build:

```bash
rm -rf build
cmake -B build -S . -DCMAKE_BUILD_TYPE=Debug -DREVET_ASAN=ON
cmake --build build
ctest --test-dir build --output-on-failure
```

The sqlite tests and a torture benchmark against each SQLite engine ([config.md](config.md#sqlite-engine)):

```bash
scripts/build_sqlite_engine.sh libsql    # once per engine; turso needs cargo
scripts/build_sqlite_engine.sh turso
scripts/sqlite_ab.sh                     # sqlite plus every engine built; or name them
TORTURE_ARGS="--seconds 30 --threads 16" scripts/sqlite_ab.sh sqlite turso
```

`sqlite_torture` (`benchmarks/sqlite_torture.cpp`) runs transfers between accounts from many threads, checks that no reader sees money in flight and that every balance matches the ledger, then kills a writing process and checks the database again. Each engine builds in `build/ab-<engine>`.

## Conventions

There's no formal style guide — the `.clang-format` and `.clang-tidy` files are the source of truth. Highlights:

- C++23. Use `co_await` over manual continuations where possible.
- 120-column line limit. Pointer alignment left (`int* x`).
- `snake_case` for variables and functions. `PascalCase` for types. `k_` prefix for compile-time constants.
- Prefer header-only when it's plausible — framework's surface is mostly in `include/revet/*.hpp`. Move to `src/` only when you'd otherwise drag a heavy library into every TU.
- Throw on hard errors at framework boundaries (e.g. `crypto::get_key` on a malformed key, `http::Error` on bad response). Don't return error codes.
- Don't write comments that restate the code. Do write a one-line comment when a constraint or non-obvious invariant lives in the next few lines.

For new framework features, add tests in `tests/` (C++) or the codegen fixture in `tests/codegen/`. The bar for merging: full suite still green, new feature has at least one happy-path test and one sad-path test.

## Adding a codegen script

See [codegen.md → "Adding a new codegen script"](./codegen.md#adding-a-new-codegen-script).

## Adding a `[[revet::*]]` attribute

The existing attributes (`model`, `external`, `toggle`, `form`, `export`) follow a common pattern:

1. **Decide what to scan and where to scan it.** `[[revet::model]]` is per-struct, scanned across `app/**/*.hpp`. `[[revet::external]]` is per-function-declaration, scanned in `app/apis/*.hpp` only. Pick the scope your attribute needs.
2. **Write a parser script** in `cmake/codegen/gen_<thing>.cpp`. Most existing parsers are regex-based — fine for the surface we control. Use `cmake/codegen/common.hpp` helpers (namespace tracking, write-if-changed) so your script behaves like the others.
3. **Emit a header** users can `#include`. Don't emit code into the user's TU directly; emit into `build/generated/<thing>.hpp` and `#include` from somewhere they already include (often the auto-included `routes.hpp` or `models.hpp`).
4. **Wire into CMake** — see [codegen.md](./codegen.md#adding-a-new-codegen-script).
5. **Add tests** — cover it in `tests/codegen/fixture` (refresh `expected/`) and add a C++ behavior test that exercises the generated output against the runtime.
6. **Document it** in the README's relevant section and add a row in `codegen.md`.

## Release process

There isn't one yet. Current state:

- `VERSION` is the single source of truth.
- The `revet` CLI reads it at runtime (`revet --version`).
- No git tags. No CHANGELOG. No CI.

Planned shape (not done yet):

- Bump `VERSION` → commit → `git tag v$(cat VERSION)` → push tags.
- GitHub Actions builds the framework on macOS + Ubuntu against the tag.
- A release tarball is attached to the GitHub release, checksummed.
- `install.sh --version vX.Y.Z` pins to that release.

Until that's wired, version bumps don't ship anywhere except this repo.

## Code review

There's a `revet/ultrareview` workflow for multi-agent code review on PRs:

```
/ultrareview            # review the current branch
/ultrareview <PR#>      # review a GitHub PR
```

Not a substitute for human review on anything security-sensitive.

## Reporting bugs

GitHub issues — include `revet --version`, your OS, the reproducer (project layout if relevant), and the exact failing command and output.
