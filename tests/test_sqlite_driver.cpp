#define REVET_DB_SQLITE
#include <catch2/catch_test_macros.hpp>
#include <filesystem>
#include <revet/db/common.hpp>
#include <revet/db/sqlite.hpp>
#include <revet/web.hpp>

namespace {
auto temp_db() -> std::string {
    const auto path = std::filesystem::temp_directory_path() / "revet_sqlite_driver_test.db";
    for (const char* suffix : {"", "-wal", "-shm"}) {
        std::filesystem::remove(path.string() + suffix);
    }
    return path.string();
}
} // namespace

TEST_CASE("sqlite: NULL is distinct from empty", "[sqlite]") {
    db::sqlite::Pool pool(temp_db(), 2);
    db::sqlite::Handle<db::Write> h(pool);
    h.exec("create table t (a text, b text)");
    h.exec("insert into t values (?, ?)", std::optional<std::string>{}, std::string{});
    const auto rows = h.query_nullable("select a, b from t");
    REQUIRE(rows.size() == 1);
    CHECK_FALSE(rows.at(0).at(0).has_value());
    REQUIRE(rows.at(0).at(1).has_value());
    CHECK(rows.at(0).at(1).value().empty());
}

TEST_CASE("sqlite: optional and bool bind", "[sqlite]") {
    db::sqlite::Pool pool(temp_db(), 2);
    db::sqlite::Handle<db::Write> h(pool);
    h.exec("create table t (a text, b integer)");
    h.exec("insert into t values (?, ?)", std::optional<std::string>{"x"}, true);
    CHECK(h.query("select a, b from t").at(0) == db::sqlite::Row{"x", "1"});
}

TEST_CASE("sqlite: transactions commit or roll back", "[sqlite]") {
    db::sqlite::Pool pool(temp_db(), 2);
    db::sqlite::Handle<db::Write> h(pool);
    h.exec("create table t (a integer)");
    {
        const db::sqlite::Transaction tx(h);
        h.exec("insert into t values (1)");
    }
    CHECK(h.query("select count(*) from t").at(0).at(0) == "0");
    {
        db::sqlite::Transaction tx(h);
        h.exec("insert into t values (1)");
        tx.commit();
    }
    CHECK(h.query("select count(*) from t").at(0).at(0) == "1");
}

TEST_CASE("sqlite: connections use WAL and enforce foreign keys", "[sqlite]") {
    db::sqlite::Pool pool(temp_db(), 2);
    db::sqlite::Handle<db::Read> h(pool);
    CHECK(h.query("pragma journal_mode").at(0).at(0) == "wal");
    CHECK(h.query("pragma foreign_keys").at(0).at(0) == "1");
}

TEST_CASE("sqlite: SQL need not be NUL-terminated", "[sqlite]") {
    db::sqlite::Pool pool(temp_db(), 2);
    db::sqlite::Handle<db::Read> h(pool);
    const std::string text = "select 1 garbage that must not be read";
    CHECK(h.query(std::string_view(text).substr(0, 8)).at(0).at(0) == "1");
    const std::string with_param = "select ?1 garbage that must not be read";
    CHECK(h.query(std::string_view(with_param).substr(0, 9), 2).at(0).at(0) == "2");
}

TEST_CASE("sqlite: the path can come from the environment", "[sqlite]") {
    setenv("REVET_TEST_SQLITE_PATH", temp_db().c_str(), 1);
    db::sqlite::Pool pool("env:REVET_TEST_SQLITE_PATH", 1);
    db::sqlite::Handle<db::Read> h(pool);
    CHECK(h.query("select 1").at(0).at(0) == "1");
    unsetenv("REVET_TEST_SQLITE_PATH");
    CHECK_THROWS(db::sqlite::Pool("env:REVET_TEST_SQLITE_PATH", 1));
}

TEST_CASE("sqlite: hooks run on every connection", "[sqlite]") {
    int opened = 0;
    db::sqlite::on_open([&](sqlite3*) -> void { ++opened; });
    {
        const db::sqlite::Pool pool(temp_db(), 3);
        CHECK(opened == 3);
    }
    db::sqlite::connection_hooks().clear();
}

TEST_CASE("sqlite: cached statements rebind cleanly", "[sqlite][stmt_cache]") {
    db::sqlite::Pool pool(temp_db(), 1);
    db::sqlite::Handle<db::Write> h(pool);
    h.exec("create table t (a integer, b text)");
    for (int i = 0; i < 5; ++i) {
        h.exec("insert into t values (?, ?)", i, std::format("v{}", i));
    }
    // Same SQL text, different arguments, many times: one prepared statement reused.
    for (int i = 0; i < 5; ++i) {
        const auto rows = h.query("select b from t where a = ?", i);
        REQUIRE(rows.size() == 1);
        CHECK(rows.at(0).at(0) == std::format("v{}", i));
    }
    // Fewer arguments than placeholders: the unbound one is NULL, not the previous call's value.
    CHECK(h.query("select count(*) from t where a = ? or b = ?", 1, "v2").at(0).at(0) == "2");
    CHECK(h.query("select count(*) from t where a = ? or b = ?", 3).at(0).at(0) == "1");
}

TEST_CASE("sqlite: cached statements survive schema changes and errors", "[sqlite][stmt_cache]") {
    db::sqlite::Pool pool(temp_db(), 1);
    db::sqlite::Handle<db::Write> h(pool);
    h.exec("create table t (a integer)");
    h.exec("insert into t values (1)");
    CHECK(h.query("select * from t").at(0).size() == 1);
    h.exec("alter table t add column b text default 'x'");
    // SELECT * was compiled for one column; SQLite re-prepares it after the schema change.
    CHECK(h.query("select * from t").at(0) == db::sqlite::Row{"1", "x"});
    CHECK_THROWS(h.query("select * from nope where a = ?", 1));
    // A failed step leaves the cached statement reusable.
    h.exec("create unique index t_a on t(a)");
    CHECK_THROWS(h.exec("insert into t (a) values (?)", 1));
    h.exec("insert into t (a) values (?)", 2);
    CHECK(h.query("select count(*) from t").at(0).at(0) == "2");
}

TEST_CASE("sqlite: query_as reads native types with the text path's results", "[sqlite][typed]") {
    db::sqlite::Pool pool(temp_db(), 1);
    db::sqlite::Handle<db::Write> h(pool);
    h.exec("create table t (v)"); // no affinity: each row keeps its own storage type
    h.exec("insert into t values (1), (0), (-7), (3.0), (2.5), (0.1 + 0.2), ('42'), ('0'), ('f'), ('x'), "
           "(9223372036854775807), (-9223372036854775808), (4294967296), (1e300), (null), ('')");
    const auto old_path = [&]<typename T> -> std::vector<std::optional<T>> {
        std::vector<std::optional<T>> out;
        for (const auto& row : h.query_nullable("select v from t order by rowid")) {
            try {
                out.push_back(std::get<0>(db::typed<std::optional<T>>(db::sqlite::NullableResult{row}).at(0)));
            } catch (const std::exception&) {
                out.emplace_back(std::nullopt);
            }
        }
        return out;
    };
    const auto new_path = [&]<typename T> -> std::vector<std::optional<T>> {
        std::vector<std::optional<T>> out;
        const auto n = static_cast<int>(h.scalar<std::int64_t>("select count(*) from t").value_or(0));
        for (int i = 1; i <= n; ++i) {
            try {
                out.push_back(std::get<0>(h.query_as<std::optional<T>>("select v from t where rowid = ?", i).at(0)));
            } catch (const std::exception&) {
                out.emplace_back(std::nullopt);
            }
        }
        return out;
    };
    CHECK(new_path.operator()<std::int64_t>() == old_path.operator()<std::int64_t>());
    CHECK(new_path.operator()<int>() == old_path.operator()<int>());
    CHECK(new_path.operator()<unsigned>() == old_path.operator()<unsigned>());
    CHECK(new_path.operator()<double>() == old_path.operator()<double>());
    CHECK(new_path.operator()<bool>() == old_path.operator()<bool>());
    CHECK(new_path.operator()<std::string>() == old_path.operator()<std::string>());
    // NULL into a non-optional still throws.
    CHECK_THROWS(h.query_as<int>("select null"));
    CHECK(h.scalar<double>("select 0.1 + 0.2") ==
          std::get<0>(db::typed<double>(h.query_nullable("select 0.1 + 0.2")).at(0)));
    CHECK_FALSE(h.scalar<int>("select v from t where 0").has_value());
}

// A build links exactly the SQLite it names: the header it compiled against, the library it
// linked, and for the default engine the bundled release. macOS's libsqlite3 used to be picked up
// silently this way.
TEST_CASE("sqlite: the build links the SQLite it compiled against", "[sqlite][engine]") {
    CHECK(std::string_view(sqlite3_sourceid()) == SQLITE_SOURCE_ID);
    CHECK(db::sqlite::engine_version() == SQLITE_VERSION);
    if (!db::sqlite::bundled_version().empty()) {
        CHECK(db::sqlite::engine_version() == db::sqlite::bundled_version());
    }
}

// The bundled SQLite (cmake/sqlite_bundled.cmake): stock defaults and limits except fast secure_delete
// and 500000 parameters, plus the features Revet apps use. Skipped on other builds (system library, libsql, turso).
TEST_CASE("sqlite: the bundled SQLite has stock defaults and the features apps use", "[sqlite][engine]") {
    if (db::sqlite::bundled_version().empty()) {
        SKIP("not the bundled SQLite: " << db::sqlite::engine() << " " << db::sqlite::engine_version());
    }
    db::sqlite::Pool pool(temp_db(), 1);
    db::sqlite::Handle<db::Write> h(pool);
    CHECK(h.scalar<int>("pragma auto_vacuum") == 0);
    CHECK(h.scalar<int>("pragma recursive_triggers") == 0);
    CHECK(h.scalar<int>("pragma legacy_alter_table") == 0);
    CHECK(h.scalar<int>("pragma secure_delete") == 2); // FAST
    CHECK(h.scalar<int>("pragma checkpoint_fullfsync") == 1);
    CHECK(h.scalar<int>("pragma trusted_schema") == 1);
    CHECK(sqlite3_limit(h.native(), SQLITE_LIMIT_VARIABLE_NUMBER, -1) == 500000);
    // Double-quoted strings still read as literals when no such column exists (stock DQS=3).
    CHECK(h.scalar<std::string>("select \"dqs\"") == "dqs");
    // Full-text search, R*Tree, math and percentile functions, dbstat, JSON.
    h.exec("create virtual table docs using fts5(body)");
    h.exec("insert into docs(body) values ('hello sqlite world'), ('other')");
    CHECK(h.scalar<int>("select count(*) from docs where docs match 'sqlite'") == 1);
    h.exec("create virtual table legacy using fts4(body)");
    h.exec("create virtual table boxes using rtree(id, minx, maxx)");
    h.exec("insert into boxes values (1, 0, 10)");
    CHECK(h.scalar<int>("select id from boxes where minx <= 5 and maxx >= 5") == 1);
    CHECK(h.scalar<double>("select sqrt(16)") == 4.0);
    CHECK(h.scalar<double>("select median(value) from json_each('[1,2,3]')") == 2.0);
    CHECK(h.scalar<int>("select count(*) > 0 from dbstat") == 1);
}

TEST_CASE("sqlite: a second statement is refused when only the first would run", "[sqlite]") {
    db::sqlite::Pool pool(temp_db(), 1);
    db::sqlite::Handle<db::Write> h(pool);
    h.exec("create table a (x integer); create table b (n integer)"); // no arguments: a script runs whole
    h.exec("insert into a values (0); insert into b values (0)");

    const std::string two = "update a set x = ?; update b set n = n + 1";
    CHECK_THROWS_AS(h.exec(two, 7), std::runtime_error);
    CHECK_THROWS_AS(h.exec(two, 7), std::runtime_error); // and again: the failure is not cached as a success
    CHECK_THROWS_AS(h.scalar<int>("select 1; select 2"), std::runtime_error);
    CHECK_THROWS_AS(h.query_as<int>("select 1; select 2"), std::runtime_error);
    CHECK_THROWS_AS(h.query_nullable("select 1; select 2"), std::runtime_error);
    CHECK(h.scalar<int>("select x from a") == 0); // refused before anything ran
    CHECK(h.scalar<int>("select n from b") == 0);

    // Blanks, semicolons and comments after the statement are not a second one.
    CHECK_NOTHROW(h.exec("update a set x = ?; -- done\n ; /* really */ ", 7));
    CHECK_NOTHROW(h.exec("update a set x = ? /* open comment", 8));
    CHECK(h.scalar<int>("select x from a;") == 8);
}

TEST_CASE("sqlite: a read handle cannot write", "[sqlite]") {
    db::sqlite::Pool pool(temp_db(), 1);
    {
        db::sqlite::Handle<db::Write> w(pool);
        w.exec("create table t (x integer); insert into t values (1)");
    }
    db::sqlite::Handle<db::Read> r(pool);
    CHECK_THROWS_AS(r.query("delete from t"), std::logic_error);
    CHECK_THROWS_AS(r.query("delete from t where x = ?", 1), std::logic_error);
    CHECK_THROWS_AS(r.query("select 1; delete from t"), std::logic_error);
    CHECK_THROWS_AS(r.query_as<int>("delete from t returning x"), std::logic_error);
    CHECK(r.scalar<int>("select count(*) from t") == 1);
    CHECK(r.query("select 1; select 2") == db::sqlite::Result{{"1"}, {"2"}});
    CHECK(r.query("pragma table_info(t)").size() == 1);
    CHECK(r.query(std::string_view("select 1; \0 select 2", 20)) == db::sqlite::Result{{"1"}}); // ends at the NUL
    {
        db::sqlite::Handle<db::Write> w(pool); // the same connection, re-entrantly
        w.query("delete from t");
    }
    CHECK(r.scalar<int>("select count(*) from t") == 0);
    // A statement a write handle left in the shared cache is still refused.
    CHECK_THROWS_AS(r.query("delete from t"), std::logic_error);
}
