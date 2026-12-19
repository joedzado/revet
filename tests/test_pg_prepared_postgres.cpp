// db::postgres prepares statements with arguments once per connection. These tests check that a
// prepared statement gives the same answers as an unprepared one, survives a schema change and a
// reset connection, and that REVET_PG_PREPARE=0 turns it off. Skipped unless REVET_TEST_PG_URL is set.
#include <catch2/catch_test_macros.hpp>
#include <cstdlib>
#include <optional>
#include <revet/db/postgres.hpp>
#include <stdexcept>
#include <string>
#include <string_view>

using db::Write;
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

// Count of rows in pg_prepared_statements for this session.
auto prepared_count(Handle<Write>& h) -> long long {
    return h.scalar<long long>("select count(*) from pg_prepared_statements").value_or(-1);
}

} // namespace

TEST_CASE("postgres prepared: repeated statements give the same rows", "[postgres]") {
    require_pg();
    Pool pool(test_url(), 1);
    Handle<Write> h(pool);
    h.exec("drop table if exists e2e_prep");
    h.exec("create table e2e_prep (id int primary key, name text)");
    for (int i = 0; i < 20; ++i) {
        h.exec("insert into e2e_prep values (?, ?)", i, std::string("n") + std::to_string(i));
    }
    // Past the server's fifth run a prepared statement may switch to a generic plan.
    for (int round = 0; round < 8; ++round) {
        const auto rows = h.query("select id, name from e2e_prep where id >= ? order by id", 15);
        REQUIRE(rows.size() == 5);
        CHECK(rows[0][0] == "15");
        CHECK(rows[4][1] == "n19");
        CHECK(h.query("select name from e2e_prep where id = ?", round)[0][0] == "n" + std::to_string(round));
    }
    CHECK(prepared_count(h) == 3); // the insert and two selects
    h.exec("drop table e2e_prep");
}

TEST_CASE("postgres prepared: a schema change does not break the statement for good", "[postgres]") {
    require_pg();
    Pool pool(test_url(), 1);
    Handle<Write> h(pool);
    h.exec("drop table if exists e2e_prep_alter");
    h.exec("create table e2e_prep_alter (id int, a text)");
    h.exec("insert into e2e_prep_alter values (?, ?)", 1, std::string("x"));
    REQUIRE(h.query("select * from e2e_prep_alter where id = ?", 1)[0].size() == 2);

    h.exec("alter table e2e_prep_alter add column b text default 'y'");
    // The server may refuse the old statement once; the call after must see the new column.
    try {
        (void)h.query("select * from e2e_prep_alter where id = ?", 1);
    } catch (const std::runtime_error& e) {
        CHECK(std::string_view(e.what()).contains("cached plan"));
    }
    const auto row = h.query("select * from e2e_prep_alter where id = ?", 1);
    REQUIRE(row.size() == 1);
    CHECK(row[0].size() == 3);
    CHECK(row[0][2] == "y");
    h.exec("drop table e2e_prep_alter");
}

TEST_CASE("postgres prepared: a bad statement throws and is not kept", "[postgres]") {
    require_pg();
    Pool pool(test_url(), 1);
    Handle<Write> h(pool);
    CHECK_THROWS_AS(h.query("select no_such_column from pg_class where oid = ?", 1), std::runtime_error);
    CHECK_THROWS_AS(h.query("select no_such_column from pg_class where oid = ?", 1), std::runtime_error);
    CHECK(prepared_count(h) == 0);
}

TEST_CASE("postgres prepared: statements outlive a rolled-back transaction", "[postgres]") {
    require_pg();
    Pool pool(test_url(), 1);
    {
        Handle<Write> h(pool);
        const db::postgres::Transaction tx(h);
        CHECK(h.query("select ?::int + 1", 41)[0][0] == "42");
        CHECK_THROWS_AS(h.exec("select 1/(?::int)", 0), std::runtime_error);
    } // rolled back
    Handle<Write> h(pool);
    CHECK(h.query("select ?::int + 1", 1)[0][0] == "2");
    CHECK(h.query("select 1/(?::int)", 1)[0][0] == "1");
}

TEST_CASE("postgres prepared: REVET_PG_PREPARE=0 sends each statement unprepared", "[postgres]") {
    require_pg();
    ::setenv("REVET_PG_PREPARE", "0", 1);
    Pool pool(test_url(), 1);
    ::unsetenv("REVET_PG_PREPARE");
    Handle<Write> h(pool);
    CHECK(h.query("select ?::int * 2", 21)[0][0] == "42");
    CHECK(prepared_count(h) == 0);
}
