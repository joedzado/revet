# Vendored third-party sources

| Library | Version | License | Source | Notes |
|---|---|---|---|---|
| sceptre | 0.1.0 | MIT (`sceptre/LICENSE`) | joedzado/sceptre (include/sceptre.hpp + LICENSE) | header-only |
| CTRE | 3.11.0 | Apache-2.0 with LLVM exceptions (`ctre/LICENSE`) | hanickadot/compile-time-regular-expressions (include/ + LICENSE) | header-only |
| simdjson | 5.2.0 | Apache-2.0 (`simdjson/LICENSE`); upstream also offers MIT | simdjson/simdjson release (simdjson.h, simdjson.cpp, LICENSE) | amalgamation; embeds code under BSD-3-Clause, BSL-1.0 and MIT, notices inline |
| libsodium | 1.0.22 | ISC (`LICENSE` inside the tarball) | jedisct1/libsodium release tarball, sha256 adbdd8f16149e81ac6078a03aca6fc03b592b89ef7b5ed83841c086191be3349 | build with ./configure && make |
| zlib-ng | 2.3.3 | Zlib (`LICENSE.md` inside the tarball) | zlib-ng/zlib-ng release tarball (archive/refs/tags/2.3.3.tar.gz), sha256 f9c65aa9c852eb8255b636fd9f07ce1c406f061ec19a2e7d508b318ca0c907d1 | built with its CMake, native zng_* API, static; HTTP gzip. Off with -DREVET_ZLIB_NG=OFF |
| SQLite | 3.55.0 | Public domain (`THIRD_PARTY_LICENSES`) | sqlite.org amalgamation zip (sqlite-amalgamation-3550000.zip), sha256 c3408626159420e3096ff78825648787eb92e3e1250ecbae1ea096cfeb1fd782, SHA3-256 d1ae05ff834bde94ce8d795034d3727ea12fae09711b96703539ba580b824214 (as sqlite.org lists) | built by cmake/sqlite_bundled.cmake: stock defaults + FTS/R*Tree/math, one-write WAL frames, F_BARRIERFSYNC, PGO profile `sqlite3.profdata` (scripts/sqlite_pgo.sh) |
| FTXUI | 7.0.3 | MIT (`ftxui/LICENSE`) | ArthurSonzogni/FTXUI release (include/, src/, cmake/, LICENSE) | CMakeLists: examples/ and doc/ subdirs patched out |
| htmx | 2.0.4–2.0.11, 4.0.0, 4.0.1 (default 2.0.11) | 0BSD (`htmx/LICENSE`) | bigskysoftware/htmx releases (htmx.min.js) | 0BSD needs no attribution |

All are compatible with revet's MIT license. Apps that ship binaries link libsodium, simdjson, zlib-ng and SQLite
(and serve htmx): their distributions should carry those licenses' notices.
