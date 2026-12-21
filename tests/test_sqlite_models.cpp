// Generated model queries against db::sqlite. The generator runs on tests/models_fixture at
// build time and its models.hpp and queries.hpp are compiled here: reading a model from a row
// in place has to give exactly what from_row gives for the same row as text.
#include <bit>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <queries.hpp>
#include <revet/db/sqlite.hpp>
#include <revet/thread_pool.hpp>
#include <stdexcept>
#include <string>
#include <typeinfo>
#include <vector>

namespace {
auto temp_db() -> std::string {
    const auto path = std::filesystem::temp_directory_path() / "revet_sqlite_models_test.db";
    for (const char* suffix : {"", "-wal", "-shm"}) {
        std::filesystem::remove(path.string() + suffix);
    }
    return path.string();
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

// A value, or the type of what was thrown instead of one.
template<typename T>
struct Outcome {
    std::optional<T> value;
    std::string thrown;
};
template<typename F>
auto outcome_of(const F& f) -> Outcome<std::invoke_result_t<const F&>> {
    try {
        return {.value = f(), .thrown = ""};
    } catch (const std::exception& e) {
        return {.value = std::nullopt, .thrown = typeid(e).name()};
    }
}

auto same(double a, double b) -> bool {
    return std::bit_cast<std::uint64_t>(a) == std::bit_cast<std::uint64_t>(b);
}
auto same(const Item& a, const Item& b) -> bool {
    return a.id == b.id && a.title == b.title && a.price.has_value() == b.price.has_value() &&
           (!a.price || same(*a.price, *b.price)) && a.tags == b.tags;
}
auto same(const Flags& a, const Flags& b) -> bool {
    return a.on == b.on && std::bit_cast<std::uint32_t>(a.ratio) == std::bit_cast<std::uint32_t>(b.ratio) &&
           a.n == b.n && same(a.total, b.total) && a.maybe == b.maybe && a.ok == b.ok;
}

// Doubles of every kind a column holds: short decimals, sums that carry rounding noise,
// whole numbers, the very large and very small, and arbitrary bit patterns.
auto sample_doubles() -> std::vector<double> {
    std::vector<double> out = {0.0,
                               -0.0,
                               1.0,
                               -1.0,
                               0.1,
                               0.2,
                               0.1 + 0.2,
                               1.0 / 3.0,
                               2.0 / 3.0,
                               12.345,
                               13.345,
                               199.99,
                               0.07,
                               1e15,
                               1e16,
                               1e21,
                               1e22,
                               1e23,
                               123456789012345.0,
                               1234567890123456.0,
                               999999999999999.0,
                               9999999999999998.0,
                               0.999999999999999,
                               0.9999999999999999,
                               9.5e-9,
                               1e-8,
                               1.5e-300,
                               4.9e-324,
                               1.7976931348623157e308,
                               5e-324,
                               2.2250738585072014e-308,
                               1e37,
                               1e38,
                               72057594037927936.0};
    for (int i = 0; i < 400; ++i) {
        out.push_back(12.345 + static_cast<double>(i));
        out.push_back(static_cast<double>(i) * 0.01);
        out.push_back(static_cast<double>(i) / 7.0);
        out.push_back(std::ldexp(static_cast<double>((i * 2) + 1), i - 200));
    }
    std::uint64_t x = 0x9E3779B97F4A7C15ULL;
    for (int i = 0; i < 4000; ++i) {
        x ^= x << 13U;
        x ^= x >> 7U;
        x ^= x << 17U;
        const double bits = std::bit_cast<double>(x);
        if (std::isfinite(bits)) {
            out.push_back(bits);
        }
        // A decimal of 1 to 17 digits at a random scale, as an application would store.
        const auto digits = 1 + static_cast<int>(x % 17U);
        const double mantissa = static_cast<double>(x % 100000000000000000ULL) / std::pow(10.0, 17 - digits);
        out.push_back(std::round(mantissa) / std::pow(10.0, static_cast<double>((x >> 20U) % 12U)));
    }
    return out;
}
} // namespace

// The engines differ in how many digits they print (17 or 15), so the reference is always the
// text the engine in use gives.
TEST_CASE("sqlite: a float column read as a double is what its text parses to", "[sqlite][models]") {
    db::sqlite::Pool pool(temp_db(), 1);
    const auto values = sample_doubles();
    {
        db::sqlite::Handle<db::Write> h(pool);
        h.exec("CREATE TABLE d (id INTEGER PRIMARY KEY, v REAL)");
        db::sqlite::Transaction tx(h);
        for (const double v : values) {
            h.exec("INSERT INTO d (v) VALUES (?)", v);
        }
        tx.commit();
    }
    const db::sqlite::Handle<db::Read> h(pool);
    const auto text = h.query("SELECT v FROM d ORDER BY id");
    // std::stod, which a model's double goes through, refuses a subnormal; so must the in-place read.
    const auto mapped = h.query_map("SELECT v FROM d ORDER BY id", [](const db::sqlite::Columns& c) -> auto {
        return outcome_of([&] -> double { return revet::json::detail::col_double(c, 0); });
    });
    REQUIRE(text.size() == values.size());
    REQUIRE(mapped.size() == values.size());
    std::size_t direct = 0;
    for (std::size_t i = 0; i < values.size(); ++i) {
        const std::string& cell = text.at(i).at(0);
        INFO("row " << i << " text " << cell);
        // What the text conversions give: db::detail::convert for a typed read, std::stod for a
        // model. Either may refuse a value the engine printed, and then so must the in-place read.
        const auto converted =
            outcome_of([&] -> double { return db::detail::convert<double>(std::optional<std::string>(cell), 0); });
        const auto typed = outcome_of([&] -> double {
            return h.scalar<double>("SELECT v FROM d WHERE id = ?", static_cast<std::int64_t>(i) + 1).value();
        });
        REQUIRE(typed.thrown == converted.thrown);
        REQUIRE(typed.value.has_value() == converted.value.has_value());
        if (converted.value && typed.value) {
            REQUIRE(same(*typed.value, *converted.value));
        }
        const auto stod = outcome_of([&] -> double { return std::stod(cell); });
        REQUIRE(mapped.at(i).thrown == stod.thrown);
        REQUIRE(mapped.at(i).value.has_value() == stod.value.has_value());
        if (stod.value && mapped.at(i).value) {
            REQUIRE(same(*mapped.at(i).value, *stod.value));
        }
        direct += db::detail::reads_back_from_15_digits(values.at(i)) ? 1U : 0U;
    }
    // Most of them are read without going through text at all.
    REQUIRE(direct > values.size() / 3);
    REQUIRE(direct < values.size());
}

TEST_CASE("sqlite: reads_back_from_15_digits accepts only what 15 digits can carry", "[sqlite][models]") {
    using db::detail::reads_back_from_15_digits;
    for (const double yes : {0.0, 1.0, -1.0, 0.1, 0.3, 12.345, 199.99, 1e15, 1e22, 123456789012345.0, 1e-7, 0.5}) {
        INFO(yes);
        REQUIRE(reads_back_from_15_digits(yes));
    }
    for (const double no : {0.1 + 0.2, 1.0 / 3.0, -0.0, 1234567890123456.7, 0.9999999999999999,
                            std::numeric_limits<double>::infinity(), -std::numeric_limits<double>::infinity(),
                            std::numeric_limits<double>::quiet_NaN(), 4.9e-324, 1.7976931348623157e308}) {
        INFO(no);
        REQUIRE_FALSE(reads_back_from_15_digits(no));
    }
}

TEST_CASE("sqlite: a model read in place equals from_row for cells of every storage type", "[sqlite][models]") {
    db::sqlite::Pool pool(temp_db(), 1);
    {
        db::sqlite::Handle<db::Write> h(pool);
        // No column types: each cell keeps the type it was given.
        h.exec("CREATE TABLE cells (id INTEGER PRIMARY KEY, a, b, c, d)");
        const char* const values =
            "(1, 'title', 9.5, 1), (42, '', NULL, 0), (-7, 'x', 3, 'true'), (9223372036854775807, 'big', 0.1, 2),"
            "(12.0, 'float id', '4.25', NULL), ('15', 77, 1e300, '1'), ('  8', x'6869', '', 1.0),"
            "(NULL, 'null id', 1, 1), ('abc', 'bad id', 1, 1), (3, 'bad price', 'abc', 1), ('', 'empty id', 2.5, 1),"
            "(5, NULL, 0.30000000000000004, 1), (99999999999, 'wide', -0.0, 1), (x'3132', 'blob id', x'332e35', 1),"
            "(1e3, 'exp', 5, 1), (4.9, 'frac', 7, 1), ('12abc', 'tail', '1.5x', 1), (6, 'inf', 9e999, 1)";
        h.exec(std::string("INSERT INTO cells (a, b, c, d) VALUES ") + values);
    }
    const db::sqlite::Handle<db::Read> h(pool);
    const auto ids = h.query_as<std::int64_t>("SELECT id FROM cells ORDER BY id");
    REQUIRE(ids.size() == 18);
    for (const auto& [id] : ids) {
        INFO("row " << id);
        const auto raw = h.query("SELECT a, b, c, d FROM cells WHERE id = ?", id);
        REQUIRE(raw.size() == 1);

        // Item: int64, string, optional<double>, then a vector that neither reader fills.
        const auto item_row = outcome_of([&] -> auto { return revet::json::from_row<Item>(raw.at(0)); });
        const auto item_cols = outcome_of([&] -> auto {
            return h.query_map("SELECT a, b, c, d FROM cells WHERE id = ?", revet::json::from_columns<Item>{}, id)
                .at(0);
        });
        REQUIRE(item_cols.thrown == item_row.thrown);
        REQUIRE(item_cols.value.has_value() == item_row.value.has_value());
        if (item_row.value && item_cols.value) {
            REQUIRE(same(*item_cols.value, *item_row.value));
        }

        // CountResponse: two uint32 fields, read here from the cells in every order.
        for (const char* const sql : {"SELECT a, c FROM cells WHERE id = ?", "SELECT d, a FROM cells WHERE id = ?",
                                      "SELECT c, b FROM cells WHERE id = ?"}) {
            INFO(sql);
            const auto count_raw = h.query(sql, id);
            const auto row = outcome_of([&] -> auto { return revet::json::from_row<Counts>(count_raw.at(0)); });
            const auto cols =
                outcome_of([&] -> auto { return h.query_map(sql, revet::json::from_columns<Counts>{}, id).at(0); });
            REQUIRE(cols.thrown == row.thrown);
            REQUIRE(cols.value.has_value() == row.value.has_value());
            if (row.value && cols.value) {
                REQUIRE(cols.value->count == row.value->count);
                REQUIRE(cols.value->max_allowed == row.value->max_allowed);
            }
        }

        // Flags: bool, float, int, double, optional<int>, optional<bool>, from the cells in two orders.
        for (const char* const sql :
             {"SELECT d, c, a, c, a, d FROM cells WHERE id = ?", "SELECT a, a, d, a, c, b FROM cells WHERE id = ?"}) {
            INFO(sql);
            const auto flags_raw = h.query(sql, id);
            const auto row = outcome_of([&] -> auto { return revet::json::from_row<Flags>(flags_raw.at(0)); });
            const auto cols =
                outcome_of([&] -> auto { return h.query_map(sql, revet::json::from_columns<Flags>{}, id).at(0); });
            REQUIRE(cols.thrown == row.thrown);
            REQUIRE(cols.value.has_value() == row.value.has_value());
            if (row.value && cols.value) {
                REQUIRE(same(*cols.value, *row.value));
            }
        }

        // User: strings and an optional string, which is empty for NULL and for "".
        const auto user_raw = h.query("SELECT b, a, c, d FROM cells WHERE id = ?", id);
        const auto user_row = revet::json::from_row<User>(user_raw.at(0));
        const auto user_cols =
            h.query_map("SELECT b, a, c, d FROM cells WHERE id = ?", revet::json::from_columns<User>{}, id).at(0);
        REQUIRE(user_cols.id == user_row.id);
        REQUIRE(user_cols.name == user_row.name);
        REQUIRE(user_cols.email == user_row.email);
        REQUIRE(user_cols.role == user_row.role);
    }
}

TEST_CASE("sqlite: a model query needs only the columns the model reads", "[sqlite][models]") {
    db::sqlite::Pool pool(temp_db(), 1);
    const db::sqlite::Handle<db::Read> h(pool);
    // Item's fourth field is a vector no column fills, so three columns are a whole Item.
    const auto items = h.query_map("SELECT 7, 'seven', 1.5", revet::json::from_columns<Item>{});
    REQUIRE(items.size() == 1);
    REQUIRE(items.at(0).id == 7);
    REQUIRE(items.at(0).title == "seven");
    REQUIRE(items.at(0).price == 1.5);
    // LineItem reads only qty, its second field.
    const auto lines = h.query_map("SELECT 'ignored', 3", revet::json::from_columns<Line>{});
    REQUIRE(lines.at(0).qty == 3);

    const auto short_row =
        outcome_of([&] -> auto { return h.query_map("SELECT 7, 'seven'", revet::json::from_columns<Item>{}); });
    REQUIRE(short_row.thrown == typeid(std::runtime_error).name());
    REQUIRE(h.query_map("SELECT 1 WHERE 0", revet::json::from_columns<User>{}).empty());
}

TEST_CASE("sqlite: generated model queries, called and awaited", "[sqlite][models]") {
    db::sqlite::Pool pool(temp_db(), 2);
    {
        db::sqlite::Handle<db::Write> h(pool);
        h.exec("CREATE TABLE items (id TEXT, name TEXT, email TEXT, role TEXT, owner TEXT, alt TEXT)");
        h.exec("INSERT INTO items VALUES ('u1', 'Ann', 'ann@example.com', 'admin', 'o1', 'x'),"
               "('u2', 'Bo', 'bo@example.com', NULL, 'o1', 'x'), ('u3', 'Cy', 'cy@example.com', '', 'o2', 'o1'),"
               "('u4', 'Di', 'di@example.com', 'user', 'o2', 'x')");
    }
    db::sqlite::Handle<db::Read> h(pool);
    const queries::items::ByOwnerParams params{.owner = "o1", .lim = 10};
    const auto rows = queries::items::sync_by_owner(h, params);
    REQUIRE(rows.size() == 3);
    REQUIRE(rows.at(0).id == "u1");
    REQUIRE(rows.at(0).role == std::optional<std::string>("admin"));
    REQUIRE(rows.at(1).name == "Bo");
    REQUIRE_FALSE(rows.at(1).role.has_value());
    REQUIRE(rows.at(2).email == "cy@example.com");
    REQUIRE_FALSE(rows.at(2).role.has_value());
    REQUIRE(queries::items::sync_by_owner(h, {.owner = "o1", .lim = 1}).size() == 1);
    REQUIRE(queries::items::sync_by_owner(h, {.owner = "nobody", .lim = 5}).empty());

    std::vector<User> awaited;
    // run_task waits for the coroutine, so the captured locals outlive it.
    // NOLINTNEXTLINE(cppcoreguidelines-avoid-capturing-lambda-coroutines)
    run_task([&] -> web::Task<void> {
        awaited = co_await queries::items::by_owner(h, params);
        co_return;
    });
    REQUIRE(awaited.size() == 3);
    REQUIRE(awaited.at(2).id == "u3");
    REQUIRE(awaited.at(0).role == std::optional<std::string>("admin"));

    REQUIRE(queries::items::sync_everyone(h).size() == 4);
    std::vector<User> all;
    // NOLINTNEXTLINE(cppcoreguidelines-avoid-capturing-lambda-coroutines)
    run_task([&] -> web::Task<void> {
        all = co_await queries::items::everyone(h);
        co_return;
    });
    REQUIRE(all.size() == 4);
    REQUIRE(all.at(3).role == std::optional<std::string>("user"));
}

TEST_CASE("sqlite: query_map hands each row to the function", "[sqlite][models]") {
    db::sqlite::Pool pool(temp_db(), 1);
    {
        db::sqlite::Handle<db::Write> h(pool);
        h.exec("CREATE TABLE t (id INTEGER PRIMARY KEY, name TEXT, score REAL)");
        h.exec("INSERT INTO t VALUES (1, 'a', 1.5), (2, NULL, NULL), (3, '', 0.1)");
    }
    const db::sqlite::Handle<db::Read> h(pool);
    struct Seen {
        std::size_t columns = 0;
        std::optional<std::int64_t> id;
        std::string name;
        bool name_empty = false;
        std::optional<double> score;
        bool id_is_real = false;
        std::string past_end;
    };
    const auto seen = h.query_map(
        "SELECT id, name, score FROM t WHERE id >= ? ORDER BY id",
        [](const db::sqlite::Columns& c) -> Seen {
            return {.columns = c.size(),
                    .id = c.integer(0),
                    .name = std::string(c.text(1)),
                    .name_empty = c.empty(1),
                    .score = c.real(2),
                    .id_is_real = c.real(0).has_value(),
                    .past_end = std::string(c.text(9))};
        },
        1);
    REQUIRE(seen.size() == 3);
    REQUIRE(seen.at(0).columns == 3);
    REQUIRE(seen.at(0).id == 1);
    REQUIRE(seen.at(0).name == "a");
    REQUIRE_FALSE(seen.at(0).name_empty);
    REQUIRE(seen.at(0).score == 1.5);
    REQUIRE_FALSE(seen.at(0).id_is_real);
    REQUIRE(seen.at(0).past_end.empty());
    REQUIRE(seen.at(1).name_empty);
    REQUIRE_FALSE(seen.at(1).score.has_value());
    REQUIRE(seen.at(2).name_empty);
    REQUIRE(seen.at(2).score == 0.1);
    // A failing statement throws as query does, and a throwing function leaves the handle usable.
    REQUIRE_THROWS_AS(h.query_map("SELECT nope FROM t", [](const db::sqlite::Columns&) -> int { return 0; }),
                      std::runtime_error);
    REQUIRE_THROWS_AS(
        h.query_map("SELECT id FROM t", [](const db::sqlite::Columns&) -> int { throw std::logic_error("stop"); }),
        std::logic_error);
    REQUIRE(h.query_map("SELECT id FROM t", [](const db::sqlite::Columns& c) -> std::int64_t {
        return c.integer(0).value_or(-1);
    }) == std::vector<std::int64_t>{1, 2, 3});
}

// Known bug; see test_repro_server.cpp for [!shouldfail].
TEST_CASE("sqlite: a model field refuses a number it cannot hold", "[repro][!shouldfail]") {
    db::sqlite::Pool pool(temp_db(), 1);
    const db::sqlite::Handle<db::Read> h(pool);
    CHECK_THROWS(h.query_as<uint32_t>("select -1")); // what the typed queries already do
    CHECK_THROWS(h.query_map("select -1, 5000000000", revet::json::from_columns<Counts>{}));
}
