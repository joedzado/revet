// The statement cache of one SQLite connection, on its own: which statement makes room when it is full.
#include <catch2/catch_test_macros.hpp>
#include <cstddef>
#include <revet/db/sqlite.hpp>
#include <sqlite3.h>
#include <string>
#include <vector>

namespace {
using db::sqlite::detail::schema_generation;
using db::sqlite::detail::StmtCache;

// An in-memory database that closes after the cache declared below it has let its statements go.
struct Db {
    sqlite3* handle = nullptr;
    Db() {
        REQUIRE(sqlite3_open(":memory:", &handle) == SQLITE_OK);
        REQUIRE(sqlite3_exec(handle, "CREATE TABLE t (id INTEGER); INSERT INTO t VALUES (1), (2), (3);", nullptr,
                             nullptr, nullptr) == SQLITE_OK);
    }
    ~Db() {
        sqlite3_close(handle);
    }
    Db(const Db&) = delete;
    auto operator=(const Db&) -> Db& = delete;
    Db(Db&&) = delete;
    auto operator=(Db&&) -> Db& = delete;

    [[nodiscard]] auto prepare(const std::string& sql) const -> sqlite3_stmt* {
        sqlite3_stmt* stmt = nullptr;
        REQUIRE(sqlite3_prepare_v2(handle, sql.c_str(), -1, &stmt, nullptr) == SQLITE_OK);
        return stmt;
    }
};

auto text(int i) -> std::string {
    return "SELECT id FROM t WHERE id > " + std::to_string(i) + ";";
}
} // namespace

TEST_CASE("statement cache: the statement used longest ago makes room", "[sqlite][cache]") {
    const Db database;
    StmtCache cache(3);
    for (int i = 0; i < 3; ++i) {
        REQUIRE(cache.put(text(i), database.prepare(text(i)), false));
    }
    // Use 0 again: 1 is now the oldest.
    REQUIRE(cache.find(text(0)) != nullptr);
    REQUIRE(cache.put(text(3), database.prepare(text(3)), false));
    REQUIRE(cache.find(text(1)) == nullptr);
    // 0, 2 and 3 are held; the lookups above and here leave 0 the oldest, then 2, then 3.
    REQUIRE(cache.find(text(0)) != nullptr);
    REQUIRE(cache.find(text(2)) != nullptr);
    REQUIRE(cache.find(text(3)) != nullptr);
    REQUIRE(cache.put(text(4), database.prepare(text(4)), false));
    REQUIRE(cache.find(text(0)) == nullptr);
    REQUIRE(cache.put(text(5), database.prepare(text(5)), false));
    REQUIRE(cache.find(text(2)) == nullptr);
    REQUIRE(cache.find(text(3)) != nullptr);
    REQUIRE(cache.find(text(4)) != nullptr);
    REQUIRE(cache.find(text(5)) != nullptr);
}

TEST_CASE("statement cache: an entry found keeps its address while others are used and dropped", "[sqlite][cache]") {
    const Db database;
    StmtCache cache(4);
    sqlite3_stmt* const first = database.prepare(text(0));
    REQUIRE(cache.put(text(0), first, false));
    StmtCache::Entry* const entry = cache.find(text(0));
    REQUIRE(entry != nullptr);
    REQUIRE(entry->stmt == first);
    for (int i = 1; i < 40; ++i) {
        REQUIRE(cache.put(text(i), database.prepare(text(i)), false));
        REQUIRE(cache.find(text(0)) == entry); // used every round, so never the oldest
        REQUIRE(entry->stmt == first);
        REQUIRE_FALSE(entry->script);
    }
}

TEST_CASE("statement cache: a statement mid-run is passed over", "[sqlite][cache]") {
    const Db database;
    StmtCache cache(2);
    sqlite3_stmt* const running = database.prepare(text(0));
    REQUIRE(cache.put(text(0), running, false));
    REQUIRE(sqlite3_step(running) == SQLITE_ROW); // rows left: busy until reset
    REQUIRE(cache.put(text(1), database.prepare(text(1)), false));
    // The oldest is the running one, so the other goes.
    REQUIRE(cache.put(text(2), database.prepare(text(2)), false));
    REQUIRE(cache.find(text(1)) == nullptr);
    REQUIRE(cache.find(text(2)) != nullptr);
    REQUIRE(cache.find(text(0))->stmt == running);

    // With every statement mid-run nothing makes room, and the new statement stays the caller's.
    sqlite3_stmt* const also_running = cache.find(text(2))->stmt;
    REQUIRE(sqlite3_step(also_running) == SQLITE_ROW);
    sqlite3_stmt* const extra = database.prepare(text(3));
    REQUIRE_FALSE(cache.put(text(3), extra, false));
    REQUIRE(cache.find(text(3)) == nullptr);
    REQUIRE(sqlite3_finalize(extra) == SQLITE_OK);

    // Once the first run ends it is the oldest idle statement again.
    REQUIRE(sqlite3_reset(running) == SQLITE_OK);
    REQUIRE(cache.find(text(2)) != nullptr);
    REQUIRE(cache.put(text(4), database.prepare(text(4)), false));
    REQUIRE(cache.find(text(0)) == nullptr);
    REQUIRE(cache.find(text(2)) != nullptr);
    sqlite3_reset(also_running);
}

TEST_CASE("statement cache: scripts are kept and make room like statements", "[sqlite][cache]") {
    const Db database;
    StmtCache cache(2);
    REQUIRE(cache.put("DELETE FROM t; INSERT INTO t VALUES (9);", nullptr, true));
    REQUIRE(cache.put(text(0), database.prepare(text(0)), false));
    StmtCache::Entry* const script = cache.find("DELETE FROM t; INSERT INTO t VALUES (9);");
    REQUIRE(script != nullptr);
    REQUIRE(script->script);
    REQUIRE(script->stmt == nullptr);
    REQUIRE(cache.put(text(1), database.prepare(text(1)), false)); // text(0) is the oldest
    REQUIRE(cache.find(text(0)) == nullptr);
    REQUIRE(cache.put(text(2), database.prepare(text(2)), false)); // now the script is
    REQUIRE(cache.find("DELETE FROM t; INSERT INTO t VALUES (9);") == nullptr);
}

TEST_CASE("statement cache: a schema change drops idle statements and keeps running ones", "[sqlite][cache]") {
    const Db database;
    StmtCache cache(8);
    sqlite3_stmt* const running = database.prepare(text(0));
    REQUIRE(cache.put(text(0), running, false));
    REQUIRE(sqlite3_step(running) == SQLITE_ROW);
    for (int i = 1; i < 6; ++i) {
        REQUIRE(cache.put(text(i), database.prepare(text(i)), false));
    }
    cache.sync(); // nothing changed: everything stays
    REQUIRE(cache.find(text(3)) != nullptr);

    schema_generation().fetch_add(1);
    cache.sync();
    for (int i = 1; i < 6; ++i) {
        REQUIRE(cache.find(text(i)) == nullptr);
    }
    REQUIRE(cache.find(text(0))->stmt == running);
    sqlite3_reset(running);

    // The cache works on from there.
    for (int i = 10; i < 30; ++i) {
        REQUIRE(cache.put(text(i), database.prepare(text(i)), false));
    }
    REQUIRE(cache.find(text(29)) != nullptr);
    REQUIRE(cache.find(text(10)) == nullptr);
    cache.clear();
    REQUIRE(cache.find(text(29)) == nullptr);
    REQUIRE(cache.put(text(1), database.prepare(text(1)), false));
}

TEST_CASE("statement cache: with no capacity nothing is kept", "[sqlite][cache]") {
    const Db database;
    StmtCache cache(0);
    REQUIRE_FALSE(cache.enabled());
    sqlite3_stmt* const stmt = database.prepare(text(0));
    REQUIRE_FALSE(cache.put(text(0), stmt, false));
    REQUIRE(cache.find(text(0)) == nullptr);
    REQUIRE(sqlite3_finalize(stmt) == SQLITE_OK);
}
