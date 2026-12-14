// Statement reuse, typed column reads and connection settings of db::sqlite.
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <revet/db/sqlite.hpp>
#include <revet/thread_pool.hpp>
#include <stdexcept>
#include <string>
#include <tuple>
#include <vector>

namespace {
auto temp_db() -> std::string {
    const auto path = std::filesystem::temp_directory_path() / "revet_sqlite_cache_test.db";
    for (const char* suffix : {"", "-wal", "-shm"}) {
        std::filesystem::remove(path.string() + suffix);
    }
    return path.string();
}

// What a call throws, or "" when it does not.
template<typename F>
auto error_of(const F& f) -> std::string {
    try {
        f();
    } catch (const std::exception& e) {
        return e.what();
    }
    return "";
}

// Drives a Task<void> to completion on the I/O pool.
template<typename MakeTask>
void run_task(MakeTask make_task) {
    web::detail::io_pool() = std::make_unique<WorkerPool>(2);
    std::mutex m;
    std::condition_variable cv;
    bool done = false;
    std::move(make_task()).start([&] -> void {
        const std::scoped_lock lk(m);
        done = true;
        cv.notify_one();
    });
    {
        std::unique_lock lk(m);
        cv.wait_for(lk, std::chrono::seconds(10), [&] -> bool { return done; });
    }
    web::detail::io_pool().reset();
    REQUIRE(done);
}

// The calls generated queries make: the handle's type is a template parameter there.
auto generated_typed(auto& db, std::int64_t min) -> std::vector<std::tuple<std::int64_t, std::optional<std::string>>> {
    return db.template query_as<std::int64_t, std::optional<std::string>>(
        "SELECT id, name FROM t WHERE id >= ? ORDER BY id;", min);
}
auto generated_scalar(auto& db) -> std::optional<std::int64_t> {
    return db.template scalar<std::int64_t>("SELECT count(*) FROM t;");
}
} // namespace

TEST_CASE("sqlite: typed reads through a generic, const or awaited handle", "[sqlite][typed]") {
    db::sqlite::Pool pool(temp_db(), 2);
    {
        db::sqlite::Handle<db::Write> h(pool);
        h.exec("create table t (id integer primary key, name text)");
        h.exec("insert into t values (1, 'a'), (2, null), (3, 'c')");
        CHECK(generated_typed(h, 2).size() == 2);
        CHECK(generated_typed(h, 2).at(0) == std::tuple<std::int64_t, std::optional<std::string>>{2, std::nullopt});
        CHECK(generated_scalar(h) == 3);
    }
    const db::sqlite::Handle<db::Read> reader(pool);
    CHECK(generated_typed(reader, 1).size() == 3);
    CHECK(generated_scalar(reader) == 3);

    std::vector<std::tuple<std::int64_t, std::optional<std::string>>> rows;
    std::optional<std::int64_t> count;
    bool threw = false; // NOLINT(misc-const-correctness): set inside the coroutine
    // run_task waits for the coroutine, so the captured locals outlive it.
    // NOLINTNEXTLINE(cppcoreguidelines-avoid-capturing-lambda-coroutines)
    run_task([&] -> web::Task<void> {
        const db::sqlite::Handle<db::Read> h(pool);
        rows = co_await h.async_query_as<std::int64_t, std::optional<std::string>>(
            "select id, name from t where id >= ? order by id", 2);
        count = co_await h.async_scalar<std::int64_t>("select count(*) from t");
        try {
            (void)co_await h.async_scalar<std::int64_t>("select count(*) from no_such_table");
        } catch (const std::runtime_error&) {
            threw = true;
        }
    });
    REQUIRE(rows.size() == 2);
    CHECK(rows.at(1) == std::tuple<std::int64_t, std::optional<std::string>>{3, "c"});
    CHECK(count == 3);
    CHECK(threw);
}

TEST_CASE("sqlite: a reused statement starts from clean bindings", "[sqlite][cache]") {
    db::sqlite::Pool pool(temp_db(), 1);
    db::sqlite::Handle<db::Write> h(pool);
    h.exec("create table t (id integer primary key, name text)");
    for (int i = 0; i < 300; ++i) {
        h.exec("insert into t (id, name) values (?, ?)", i, "n" + std::to_string(i));
    }
    for (int i = 0; i < 300; ++i) {
        CHECK(h.scalar<std::string>("select name from t where id = ?", i) == "n" + std::to_string(i));
    }
    // A parameter left out is NULL, whatever the same SQL was last run with.
    CHECK(h.query_nullable("select ?, ?", 1, 2).at(0).at(1) == "2");
    CHECK(h.query_nullable("select ?, ?", 3).at(0) == db::sqlite::NullableRow{"3", std::nullopt});
    CHECK(h.query_nullable("select ?, ?", std::nullopt, 4).at(0) == db::sqlite::NullableRow{std::nullopt, "4"});
}

TEST_CASE("sqlite: a script without parameters runs every statement, each time", "[sqlite][cache]") {
    db::sqlite::Pool pool(temp_db(), 1);
    db::sqlite::Handle<db::Write> h(pool);
    h.exec("create table a (x integer); create table b (y integer); insert into a values (1)");
    CHECK(h.scalar<int>("select count(*) from a") == 1);
    for (int round = 0; round < 3; ++round) {
        h.exec("insert into a values (2); insert into b values (3);");
    }
    CHECK(h.scalar<int>("select count(*) from a") == 4);
    CHECK(h.scalar<int>("select count(*) from b") == 3);
    // One statement with a trailing semicolon and blanks is not a script.
    CHECK(h.query("select count(*) from b ; \n").at(0).at(0) == "3");
    CHECK(h.query("select count(*) from b ; \n").at(0).at(0) == "3");
    // Rows of a script's statements come back together.
    CHECK(h.query("select 1; select 2").size() == 2);
}

TEST_CASE("sqlite: errors read the same, and the statement works again after one", "[sqlite][cache]") {
    db::sqlite::Pool pool(temp_db(), 1);
    db::sqlite::Handle<db::Write> h(pool);
    h.exec("create table t (id integer primary key)");
    h.exec("insert into t values (1)");

    // Without parameters: SQLite's message alone.
    const std::string syntax = error_of([&] -> void { h.exec("selec 1"); });
    CHECK(syntax.contains("syntax error"));
    CHECK_FALSE(syntax.contains("db::sqlite"));
    for (int round = 0; round < 2; ++round) {
        const std::string dup = error_of([&] -> void { h.exec("insert into t values (1)"); });
        CHECK(dup.contains("UNIQUE"));
        CHECK_FALSE(dup.contains("db::sqlite"));
    }

    // With parameters: the step and the SQL are named.
    CHECK(error_of([&] -> void { h.exec("selec ?", 1); }).starts_with("db::sqlite: prepare failed:"));
    for (int round = 0; round < 2; ++round) {
        CHECK(error_of([&] -> void { h.exec("insert into t values (?)", 1); }).starts_with("db::sqlite: step failed:"));
    }
    h.exec("insert into t values (?)", 2);
    CHECK(h.scalar<int>("select count(*) from t") == 2);

    // A failed statement inside a transaction leaves the transaction usable.
    {
        db::sqlite::Transaction tx(h);
        CHECK_THROWS(h.exec("insert into t values (?)", 2));
        h.exec("insert into t values (?)", 3);
        tx.commit();
    }
    CHECK(h.scalar<int>("select count(*) from t") == 3);
}

TEST_CASE("sqlite: more distinct statements than the cache holds", "[sqlite][cache]") {
    db::sqlite::Pool pool(temp_db(), 1);
    const db::sqlite::Handle<db::Read> h(pool);
    const int many = static_cast<int>(db::sqlite::statement_cache_capacity()) * 3;
    for (int round = 0; round < 2; ++round) {
        for (int i = 0; i < many; ++i) {
            CHECK(h.scalar<int>("select " + std::to_string(i) + " + ?", 1) == i + 1);
            CHECK(h.query("select " + std::to_string(i)).at(0).at(0) == std::to_string(i));
        }
    }
}

TEST_CASE("sqlite: a cached statement follows a schema change", "[sqlite][cache]") {
    db::sqlite::Pool pool(temp_db(), 2);
    db::sqlite::Handle<db::Write> h(pool);
    h.exec("create table t (a integer)");
    h.exec("insert into t values (1)");
    CHECK(h.query("select * from t").at(0).size() == 1);
    CHECK(h.query("select * from t where a = ?", 1).at(0).size() == 1);
    h.exec("drop table t");
    CHECK_THROWS(h.query("select * from t where a = ?", 1));
    h.exec("create table t (a integer, b text)");
    h.exec("insert into t values (1, 'x')");
    CHECK(h.query("select * from t").at(0) == db::sqlite::Row{"1", "x"});
    CHECK(h.query("select * from t where a = ?", 1).at(0) == db::sqlite::Row{"1", "x"});
}

TEST_CASE("sqlite: a schema change on one connection reaches statements cached on another", "[sqlite][cache]") {
    const std::string path = temp_db();
    db::sqlite::Pool readers(path, 1);
    db::sqlite::Pool writers(path, 1);
    {
        db::sqlite::Handle<db::Write> w(writers);
        w.exec("create table t (a integer)");
        w.exec("insert into t values (1)");
    }
    {
        const db::sqlite::Handle<db::Read> r(readers);
        CHECK(r.query("select * from t").at(0) == db::sqlite::Row{"1"});
        CHECK(std::get<0>(r.query_as<int>("select * from t where a = ?", 1).at(0)) == 1);
    }
    {
        db::sqlite::Handle<db::Write> w(writers);
        w.exec("drop table t; create table t (a integer, b text)");
        w.exec("insert into t values (?, ?)", 2, "y");
    }
    const db::sqlite::Handle<db::Read> r(readers);
    CHECK(r.query("select * from t").at(0) == db::sqlite::Row{"2", "y"});
    CHECK(r.query_as<int, std::string>("select * from t where a = ?", 2).at(0) == std::tuple<int, std::string>{2, "y"});
}

TEST_CASE("sqlite: the statement cache can be turned off", "[sqlite][cache]") {
    const std::size_t before = db::sqlite::statement_cache_capacity();
    db::sqlite::statement_cache_capacity() = 0;
    {
        db::sqlite::Pool pool(temp_db(), 1);
        db::sqlite::Handle<db::Write> h(pool);
        h.exec("create table t (a integer); insert into t values (1); insert into t values (2)");
        for (int round = 0; round < 3; ++round) {
            CHECK(h.scalar<int>("select count(*) from t") == 2);
            CHECK(h.scalar<int>("select a from t where a = ?", 2) == 2);
            CHECK(h.query("select a from t order by a").size() == 2);
        }
    }
    db::sqlite::statement_cache_capacity() = before;
}

TEST_CASE("sqlite: typed reads convert as text reads do", "[sqlite][typed]") {
    db::sqlite::Pool pool(temp_db(), 1);
    const db::sqlite::Handle<db::Read> h(pool);

    // Stored as the type asked for.
    CHECK(h.scalar<std::int64_t>("select 9007199254740993") == 9007199254740993LL);
    CHECK(h.scalar<double>("select 1.5") == 1.5);
    // A float is the value its text gives: all of it where the engine prints 17 digits, and
    // rounded to 15 where it prints 15.
    CHECK(h.scalar<double>("select 0.1 + 0.2") == std::stod(h.query("select 0.1 + 0.2").at(0).at(0)));
    CHECK(h.scalar<std::string>("select 'text'") == "text");
    CHECK(h.scalar<bool>("select 1") == true);
    CHECK(h.scalar<bool>("select 0") == false);

    // Stored as something else: converted when the value fits, refused when it does not.
    CHECK(h.scalar<int>("select 3.0") == 3);
    CHECK(h.scalar<int>("select '42'") == 42);
    CHECK(h.scalar<double>("select 7") == 7.0);
    CHECK(h.scalar<std::string>("select 7") == "7");
    CHECK_THROWS(h.scalar<int>("select 1.5"));
    CHECK_THROWS(h.scalar<int>("select 'abc'"));
    CHECK_THROWS(h.scalar<int>("select 5000000000"));
    CHECK_THROWS(h.scalar<std::uint8_t>("select 256"));
    CHECK_THROWS(h.scalar<std::uint64_t>("select -1"));

    // NULL needs std::optional in a row; scalar reports it as no value.
    CHECK(h.scalar<int>("select null") == std::nullopt);
    CHECK(h.scalar<int>("select 1 where 0") == std::nullopt);
    CHECK_THROWS(h.query_as<int>("select null"));
    const auto rows =
        h.query_as<std::optional<int>, std::string, double>("select null, 'a', 2.5 union all select 4, 'b', 3");
    REQUIRE(rows.size() == 2);
    CHECK(rows.at(0) == std::tuple<std::optional<int>, std::string, double>{std::nullopt, "a", 2.5});
    CHECK(rows.at(1) == std::tuple<std::optional<int>, std::string, double>{4, "b", 3.0});

    // Fewer columns than asked for is an error; more are ignored.
    CHECK(error_of([&] -> void { (void)h.query_as<int, int, int>("select 1, 2"); }) ==
          "db: query returned 2 columns, expected 3");
    CHECK(std::get<0>(h.query_as<int>("select 1, 2").at(0)) == 1);
}

TEST_CASE("sqlite: connections map the file for reads only when asked", "[sqlite]") {
    const std::int64_t before = db::sqlite::mmap_size();
    CHECK(before == 0);
    {
        db::sqlite::Pool pool(temp_db(), 1);
        const db::sqlite::Handle<db::Read> h(pool);
        CHECK(h.scalar<std::int64_t>("pragma mmap_size").value_or(0) == 0);
    }
    const std::int64_t asked = 64LL * 1024 * 1024;
    db::sqlite::mmap_size() = asked;
    {
        db::sqlite::Pool pool(temp_db(), 1);
        db::sqlite::Handle<db::Write> h(pool);
        // A build or engine without memory mapping reports 0 or nothing, and still works.
        const auto size = h.scalar<std::int64_t>("pragma mmap_size").value_or(0);
        CHECK((size == 0 || size == asked));
        h.exec("create table t (a integer)");
        h.exec("insert into t values (?)", 7);
        CHECK(h.scalar<int>("select a from t") == 7);
    }
    db::sqlite::mmap_size() = before;
}
