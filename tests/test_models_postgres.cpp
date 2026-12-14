// Generated model queries against db::postgres: the same generated models.hpp and queries.hpp
// as tests/test_sqlite_models.cpp, here against a live PostgreSQL. Runs only when
// REVET_TEST_PG_URL is set (see tests/test_postgres_e2e.cpp).
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <optional>
#include <queries.hpp>
#include <revet/db/postgres.hpp>
#include <revet/thread_pool.hpp>
#include <stdexcept>
#include <string>
#include <typeinfo>
#include <vector>

using db::Write;
using db::postgres::Columns;
using db::postgres::Handle;
using db::postgres::Pool;

namespace {
auto test_url() -> const char* {
    return std::getenv("REVET_TEST_PG_URL");
}
void require_pg() {
    if (test_url() == nullptr) {
        SKIP("REVET_TEST_PG_URL not set");
    }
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
} // namespace

TEST_CASE("postgres: query_map hands each row to the function", "[postgres][models]") {
    require_pg();
    Pool pool(test_url(), 1);
    Handle<Write> h(pool);
    h.exec("drop table if exists e2e_map");
    h.exec("create table e2e_map (id int primary key, name text, score float8)");
    h.exec("insert into e2e_map values (1, 'a', 1.5), (2, null, null), (3, '', 0.1)");
    struct Seen {
        std::size_t columns = 0;
        std::string id;
        std::string name;
        bool name_empty = false;
        std::string score;
        bool stored_number = false;
        std::string past_end;
    };
    const auto read = [](const Columns& c) -> Seen {
        return {.columns = c.size(),
                .id = std::string(c.text(0)),
                .name = std::string(c.text(1)),
                .name_empty = c.empty(1),
                .score = std::string(c.text(2)),
                .stored_number = Columns::integer(0).has_value() || Columns::real(2).has_value(),
                .past_end = std::string(c.text(9))};
    };
    const auto seen = h.query_map("select id, name, score from e2e_map where id >= ? order by id", read, 1);
    REQUIRE(seen.size() == 3);
    CHECK(seen.at(0).columns == 3);
    CHECK(seen.at(0).id == "1");
    CHECK(seen.at(0).name == "a");
    CHECK_FALSE(seen.at(0).name_empty);
    CHECK(seen.at(0).score == "1.5");
    CHECK_FALSE(seen.at(0).stored_number);
    CHECK(seen.at(0).past_end.empty());
    CHECK(seen.at(1).name_empty);
    CHECK(seen.at(1).score.empty());
    CHECK(seen.at(2).name_empty);
    CHECK(seen.at(2).score == "0.1");
    // Without arguments the SQL is sent as it is, as query does: ? is not a placeholder.
    CHECK(h.query_map("select '?' from e2e_map where id = 1", [](const Columns& c) -> std::string {
        return std::string(c.text(0));
    }) == std::vector<std::string>{"?"});
    CHECK_THROWS_AS(h.query_map("select nope from e2e_map", read), std::runtime_error);
    CHECK(h.query_map("select id from e2e_map where id > 99", read).empty());
    h.exec("drop table e2e_map");
}

TEST_CASE("postgres: a model read in place equals from_row", "[postgres][models]") {
    require_pg();
    Pool pool(test_url(), 1);
    Handle<Write> h(pool);
    h.exec("drop table if exists e2e_cells");
    h.exec("create table e2e_cells (id int primary key, a text, b text, c text, d text)");
    h.exec("insert into e2e_cells values (1, '1', 'title', '9.5', '1'), (2, '42', '', null, '0'),"
           "(3, '-7', 'x', '3', 'true'), (4, '9223372036854775807', 'big', '0.1', 't'),"
           "(5, '12.0', 'float id', '4.25', null), (6, null, 'null id', '1', '1'),"
           "(7, 'abc', 'bad id', '1', '1'), (8, '3', 'bad price', 'abc', 'f'), (9, '', 'empty', '2.5', '1'),"
           "(10, '5', null, '0.30000000000000004', '1'), (11, '12abc', 'tail', '1.5x', '1'),"
           "(12, '6', 'inf', 'Infinity', '1'), (13, '  8', 'space', '1e300', '2')");
    for (int id = 1; id <= 13; ++id) {
        INFO("row " << id);
        const auto raw = h.query("select a, b, c, d from e2e_cells where id = ?", id);
        REQUIRE(raw.size() == 1);
        const auto item_row = outcome_of([&] -> auto { return revet::json::from_row<Item>(raw.at(0)); });
        const auto item_cols = outcome_of([&] -> auto {
            return h.query_map("select a, b, c, d from e2e_cells where id = ?", revet::json::from_columns<Item>{}, id)
                .at(0);
        });
        CHECK(item_cols.thrown == item_row.thrown);
        if (item_row.value && item_cols.value) {
            CHECK(item_cols.value->id == item_row.value->id);
            CHECK(item_cols.value->title == item_row.value->title);
            CHECK(item_cols.value->price == item_row.value->price);
        }
        for (const char* const sql : {"select d, c, a, c, a, d from e2e_cells where id = ?",
                                      "select a, a, d, a, c, b from e2e_cells where id = ?"}) {
            INFO(sql);
            const auto flags_raw = h.query(sql, id);
            const auto row = outcome_of([&] -> auto { return revet::json::from_row<Flags>(flags_raw.at(0)); });
            const auto cols =
                outcome_of([&] -> auto { return h.query_map(sql, revet::json::from_columns<Flags>{}, id).at(0); });
            CHECK(cols.thrown == row.thrown);
            if (row.value && cols.value) {
                CHECK(cols.value->on == row.value->on);
                CHECK(cols.value->ratio == row.value->ratio);
                CHECK(cols.value->n == row.value->n);
                CHECK(cols.value->total == row.value->total);
                CHECK(cols.value->maybe == row.value->maybe);
                CHECK(cols.value->ok == row.value->ok);
            }
        }
        const auto user_raw = h.query("select b, a, c, d from e2e_cells where id = ?", id);
        const auto user_row = revet::json::from_row<User>(user_raw.at(0));
        const auto user_cols =
            h.query_map("select b, a, c, d from e2e_cells where id = ?", revet::json::from_columns<User>{}, id).at(0);
        CHECK(user_cols.id == user_row.id);
        CHECK(user_cols.name == user_row.name);
        CHECK(user_cols.email == user_row.email);
        CHECK(user_cols.role == user_row.role);
    }
    h.exec("drop table e2e_cells");
}

TEST_CASE("postgres: generated model queries, called and awaited", "[postgres][models]") {
    require_pg();
    Pool pool(test_url(), 2);
    Handle<Write> h(pool);
    h.exec("drop table if exists items");
    h.exec("create table items (id text, name text, email text, role text, owner text, alt text)");
    h.exec("insert into items values ('u1', 'Ann', 'ann@example.com', 'admin', 'o1', 'x'),"
           "('u2', 'Bo', 'bo@example.com', null, 'o1', 'x'), ('u3', 'Cy', 'cy@example.com', '', 'o2', 'o1'),"
           "('u4', 'Di', 'di@example.com', 'user', 'o2', 'x')");
    const queries::items::ByOwnerParams params{.owner = "o1", .lim = 10};
    const auto rows = queries::items::sync_by_owner(h, params);
    REQUIRE(rows.size() == 3);
    CHECK(rows.at(0).id == "u1");
    CHECK(rows.at(0).role == std::optional<std::string>("admin"));
    CHECK(rows.at(1).name == "Bo");
    CHECK_FALSE(rows.at(1).role.has_value());
    CHECK_FALSE(rows.at(2).role.has_value());
    CHECK(queries::items::sync_everyone(h).size() == 4);

    std::vector<User> awaited;
    std::vector<User> all;
    // run_task waits for the coroutine, so the captured locals outlive it.
    // NOLINTNEXTLINE(cppcoreguidelines-avoid-capturing-lambda-coroutines)
    run_task([&] -> web::Task<void> {
        awaited = co_await queries::items::by_owner(h, params);
        all = co_await queries::items::everyone(h);
        co_return;
    });
    REQUIRE(awaited.size() == 3);
    CHECK(awaited.at(2).id == "u3");
    REQUIRE(all.size() == 4);
    CHECK(all.at(3).role == std::optional<std::string>("user"));
    h.exec("drop table items");
}
