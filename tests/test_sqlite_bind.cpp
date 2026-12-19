#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <cstdint>
#include <cstdio>
#include <revet/db/sqlite.hpp>
#include <string>

namespace {

auto unique_db_path() -> std::string {
    static std::atomic<int> seq{0};
    return std::string("/tmp/revet_test_") + std::to_string(seq++) + ".db";
}

struct TempDb {
    std::string path;
    db::sqlite::Pool pool;

    TempDb() : path(unique_db_path()), pool(path, 2) {
        auto h = db::sqlite::Handle<db::Write>(pool);
        h.exec("CREATE TABLE t (i INTEGER, big INTEGER, d REAL, s TEXT)");
    }
    ~TempDb() {
        (void)std::remove(path.c_str());
    }
    TempDb(const TempDb&) = delete;
    auto operator=(const TempDb&) -> TempDb& = delete;
    TempDb(TempDb&&) = delete;
    auto operator=(TempDb&&) -> TempDb& = delete;
};

} // namespace

TEST_CASE("bind_arg binds numeric types natively (not as TEXT)") {
    TempDb fx;
    auto w = db::sqlite::Handle<db::Write>(fx.pool);

    const int i = 7;
    const int64_t big = 9'000'000'000LL;
    const double d = 3.5;
    const std::string s = "hi";

    w.exec("INSERT INTO t VALUES (?, ?, ?, ?)", i, big, d, s);

    auto r = db::sqlite::Handle<>(fx.pool);
    auto type_of = r.query("SELECT typeof(i), typeof(big), typeof(d), typeof(s) FROM t");
    REQUIRE(type_of.size() == 1);
    REQUIRE(type_of.at(0).at(0) == "integer");
    REQUIRE(type_of.at(0).at(1) == "integer");
    REQUIRE(type_of.at(0).at(2) == "real");
    REQUIRE(type_of.at(0).at(3) == "text");
}

TEST_CASE("bind_arg with double param preserves numeric comparison semantics") {
    TempDb fx;
    auto w = db::sqlite::Handle<db::Write>(fx.pool);

    w.exec("INSERT INTO t VALUES (?, ?, ?, ?)", 1, 0, 2.5, std::string("a"));
    w.exec("INSERT INTO t VALUES (?, ?, ?, ?)", 2, 0, 10.5, std::string("b"));

    auto r = db::sqlite::Handle<>(fx.pool);
    auto rows = r.query("SELECT s FROM t WHERE d >= ? ORDER BY d", 5.0);
    REQUIRE(rows.size() == 1);
    REQUIRE(rows.at(0).at(0) == "b");
}

TEST_CASE("bind_arg still accepts string args") {
    TempDb fx;
    auto w = db::sqlite::Handle<db::Write>(fx.pool);

    w.exec("INSERT INTO t VALUES (?, ?, ?, ?)", 1, 0, 0.0, std::string("needle"));
    w.exec("INSERT INTO t VALUES (?, ?, ?, ?)", 2, 0, 0.0, std::string("hay"));

    auto r = db::sqlite::Handle<>(fx.pool);
    auto rows = r.query("SELECT i FROM t WHERE s = ?", std::string("needle"));
    REQUIRE(rows.size() == 1);
    REQUIRE(rows.at(0).at(0) == "1");
}

// Named params: simulate generated code — struct + positional ? binding
TEST_CASE("named params: positional ? binding matches named intent") {
    TempDb fx;
    auto w = db::sqlite::Handle<db::Write>(fx.pool);

    w.exec("INSERT INTO t VALUES (?, ?, ?, ?)", 10, 0, 0.0, std::string("alice"));
    w.exec("INSERT INTO t VALUES (?, ?, ?, ?)", 20, 0, 0.0, std::string("bob"));

    // Simulates generated code: struct fields passed as positional ? args
    struct FindParams {
        int min_i;
        std::string name;
    };
    const FindParams p{.min_i = 10, .name = "alice"};

    auto r = db::sqlite::Handle<>(fx.pool);
    auto rows = r.query("SELECT s FROM t WHERE i >= ? AND s = ?", p.min_i, p.name);
    REQUIRE(rows.size() == 1);
    REQUIRE(rows.at(0).at(0) == "alice");
}

TEST_CASE("named params: repeated param passed multiple times") {
    TempDb fx;
    auto w = db::sqlite::Handle<db::Write>(fx.pool);

    w.exec("INSERT INTO t VALUES (?, ?, ?, ?)", 5, 0, 0.0, std::string("x"));
    w.exec("INSERT INTO t VALUES (?, ?, ?, ?)", 10, 0, 0.0, std::string("x"));

    struct SearchParams {
        int v;
    };
    const SearchParams p{.v = 5};

    // :v appears twice in SQL → p.v, p.v as positional args
    auto r = db::sqlite::Handle<>(fx.pool);
    auto rows = r.query("SELECT i FROM t WHERE i = ? OR i = ?", p.v, p.v);
    REQUIRE(rows.size() == 1);
    REQUIRE(rows.at(0).at(0) == "5");
}

// Regression: SQLITE_RANGE used to be ignored, so an argument with no placeholder was dropped
// without a word and a wrong query or call went unnoticed.
TEST_CASE("an argument with no placeholder throws") {
    TempDb db;
    auto h = db::sqlite::Handle<db::Write>(db.pool);
    CHECK_THROWS_AS(h.exec("INSERT INTO t (i) VALUES (1)", 42), std::invalid_argument);
    CHECK_THROWS_AS(h.query("SELECT i FROM t WHERE i = ?", 1, 2), std::invalid_argument);
    CHECK(h.query("SELECT count(*) FROM t").at(0).at(0) == "0"); // the bad insert never ran
    h.exec("INSERT INTO t (i) VALUES (?)", 7);                   // the cached statement still works afterwards
    CHECK(h.scalar<int>("SELECT i FROM t") == 7);
}

TEST_CASE("SQLite preserves embedded NUL bytes and binds nullptr safely") {
    TempDb db;
    auto h = db::sqlite::Handle<db::Write>(db.pool);
    const std::string with_nul("a\0b", 3);
    const char* null_cstr = nullptr;
    h.exec("INSERT INTO t (i, s) VALUES (?, ?)", nullptr, with_nul);
    h.exec("INSERT INTO t (i, s) VALUES (?, ?)", 2, null_cstr);

    const auto got = h.scalar<std::string>("SELECT s FROM t WHERE i IS NULL");
    REQUIRE(got.has_value());
    CHECK(got->size() == 3);
    CHECK(*got == with_nul);

    const auto rows = h.query("SELECT s FROM t WHERE i IS NULL");
    REQUIRE(rows.size() == 1);
    CHECK(rows.at(0).at(0) == with_nul);

    const auto mapped = h.query_map("SELECT s FROM t WHERE i IS NULL",
                                    [](const db::sqlite::Columns& c) -> std::string { return std::string(c.text(0)); });
    REQUIRE(mapped.size() == 1);
    CHECK(mapped.at(0) == with_nul);

    const auto second = h.query_nullable("SELECT s FROM t WHERE i = 2");
    REQUIRE(second.size() == 1);
    CHECK_FALSE(second.at(0).at(0).has_value());
}

TEST_CASE("SQLite trailing comments do not flush global schema_generation") {
    TempDb db;
    auto h = db::sqlite::Handle<db::Write>(db.pool);
    const auto before = db::sqlite::detail::schema_generation().load();
    h.exec("INSERT INTO t (i) VALUES (1); -- trailing comment\n");
    CHECK(db::sqlite::detail::schema_generation().load() == before);
}

TEST_CASE("db::detail::convert_sv<bool> handles case-insensitive booleans cleanly") {
    CHECK(db::detail::convert_sv<bool>("1", 0));
    CHECK(db::detail::convert_sv<bool>("t", 0));
    CHECK(db::detail::convert_sv<bool>("true", 0));
    CHECK(db::detail::convert_sv<bool>("TRUE", 0));
    CHECK_FALSE(db::detail::convert_sv<bool>("0", 0));
    CHECK_FALSE(db::detail::convert_sv<bool>("f", 0));
    CHECK_FALSE(db::detail::convert_sv<bool>("F", 0));
    CHECK_FALSE(db::detail::convert_sv<bool>("FALSE", 0));
    CHECK_FALSE(db::detail::convert_sv<bool>("no", 0));
}

TEST_CASE("SQLite nested Handle<Write> on same thread is reentrant (no self-deadlock)") {
    TempDb db;
    auto outer = db::sqlite::Handle<db::Write>(db.pool);
    outer.exec("INSERT INTO t (i) VALUES (10)");
    {
        auto inner = db::sqlite::Handle<db::Write>(db.pool);
        inner.exec("INSERT INTO t (i) VALUES (20)");
    }
    CHECK(outer.scalar<int>("SELECT COUNT(*) FROM t") == 2);
}
