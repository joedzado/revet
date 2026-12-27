#include <catch2/catch_test_macros.hpp>
#include <filesystem>
#include <revet/db/sqlite.hpp>
#include <revet/web.hpp>
#include <sqlite3.h>
#include <string>

namespace {
auto temp_wal_db(const char* name) -> std::string {
    const auto path = std::filesystem::temp_directory_path() / name;
    for (const char* suffix : {"", "-wal", "-shm"}) {
        std::filesystem::remove(path.string() + suffix);
    }
    return path.string();
}
} // namespace

TEST_CASE("sqlite WalCache: hits on unchanged DB and invalidates on cross-connection write", "[sqlite][wal-cache]") {
    const std::string path = temp_wal_db("revet_wal_cache_test.db");
    db::sqlite::Pool pool(path, 2);
    {
        db::sqlite::Handle<db::Write> w(pool);
        w.exec("CREATE TABLE kv (k TEXT PRIMARY KEY, v TEXT NOT NULL);");
        w.exec("INSERT INTO kv VALUES ('a', '1');");
    }

    db::sqlite::WalCache<std::string, std::string> cache(4);
    int computes = 0;

    const db::sqlite::Handle<db::Read> r(pool);
    const auto get = [&](const std::string& k) -> std::string {
        return cache.get_or_compute(r, k, [&] -> std::string {
            ++computes;
            return r.scalar<std::string>("SELECT v FROM kv WHERE k = ?;", k).value_or("");
        });
    };

    CHECK(get("a") == "1");
    CHECK(computes == 1);
    CHECK(get("a") == "1");
    CHECK(computes == 1); // cached hit

    // Write from a completely separate SQLite connection (simulating another process).
    sqlite3* ext = nullptr;
    REQUIRE(sqlite3_open(path.c_str(), &ext) == SQLITE_OK);
    REQUIRE(sqlite3_exec(ext, "UPDATE kv SET v = '2' WHERE k = 'a';", nullptr, nullptr, nullptr) == SQLITE_OK);
    sqlite3_close(ext);

    CHECK(get("a") == "2");
    CHECK(computes == 2); // invalidated by external commit
    CHECK(get("a") == "2");
    CHECK(computes == 2); // re-cached under new stamp
}

TEST_CASE("sqlite WalCache: bypasses cache inside an open transaction", "[sqlite][wal-cache]") {
    const std::string path = temp_wal_db("revet_wal_cache_tx_test.db");
    db::sqlite::Pool pool(path, 1);
    db::sqlite::Handle<db::Write> w(pool);
    w.exec("CREATE TABLE kv (k TEXT PRIMARY KEY, v TEXT NOT NULL);");
    w.exec("INSERT INTO kv VALUES ('a', '1');");

    db::sqlite::WalCache<std::string, std::string> cache(4);
    int computes = 0;
    const auto get = [&] -> std::string {
        return cache.get_or_compute(w, "a", [&] -> std::string {
            ++computes;
            return w.scalar<std::string>("SELECT v FROM kv WHERE k = 'a';").value_or("");
        });
    };

    CHECK(get() == "1");
    CHECK(computes == 1);

    {
        const db::sqlite::Transaction tx(w);
        w.exec("UPDATE kv SET v = 'uncommitted' WHERE k = 'a';");
        CHECK(w.in_transaction());
        CHECK(get() == "uncommitted"); // bypasses cache, sees own uncommitted write
        CHECK(computes == 2);
        // Roll back on scope exit without commit
    }

    CHECK(!w.in_transaction());
    CHECK(get() == "1"); // cache was never polluted by the rolled-back transaction
    CHECK(computes == 2);
}

TEST_CASE("sqlite WalCache: bounded capacity evicts least-recently-used entries", "[sqlite][wal-cache]") {
    const std::string path = temp_wal_db("revet_wal_cache_lru_test.db");
    db::sqlite::Pool pool(path, 1);
    {
        db::sqlite::Handle<db::Write> w(pool);
        w.exec("CREATE TABLE t (id INTEGER PRIMARY KEY);");
    }

    db::sqlite::WalCache<int, int> cache(2);
    const db::sqlite::Handle<db::Read> r(pool);
    int computes = 0;
    const auto fetch = [&](int k) -> int {
        return cache.get_or_compute(r, k, [&] -> int {
            ++computes;
            return k * 10;
        });
    };

    CHECK(fetch(1) == 10);
    CHECK(fetch(2) == 20);
    CHECK(cache.size() == 2);
    CHECK(fetch(1) == 10); // touches 1 -> 2 is now LRU
    CHECK(computes == 2);
    CHECK(fetch(3) == 30); // evicts 2
    CHECK(cache.size() == 2);
    CHECK(fetch(1) == 10); // still cached
    CHECK(computes == 3);
    CHECK(fetch(2) == 20); // evicted -> recomputed
    CHECK(computes == 4);
}

TEST_CASE("sqlite WalCache: in-memory database safely bypasses cache", "[sqlite][wal-cache]") {
    db::sqlite::Pool pool(":memory:", 1);
    const db::sqlite::Handle<db::Write> w(pool);
    CHECK(!pool.stamp().valid);

    db::sqlite::WalCache<int, int> cache(4);
    int computes = 0;
    CHECK(cache.get_or_compute(w, 1, [&] -> int { return ++computes; }) == 1);
    CHECK(cache.get_or_compute(w, 1, [&] -> int { return ++computes; }) == 2);
    CHECK(cache.size() == 0);
}

TEST_CASE("sqlite Handle automatically records sql span in server_timing_middleware", "[sqlite][timing]") {
    db::sqlite::Pool pool(":memory:", 1);
    db::sqlite::Handle<db::Write> w(pool);
    w.exec("CREATE TABLE t (id INTEGER PRIMARY KEY);");

    const auto mw = web::server_timing_middleware();
    const web::Request req;
    const web::Response resp = mw(req, [&] -> web::Response {
        w.exec("INSERT INTO t VALUES (1);");
        const auto cnt = w.scalar<std::int64_t>("SELECT count(*) FROM t;");
        CHECK(cnt == 1);
        return web::to_response(std::string("ok"));
    });

    const std::string_view hdr = resp.headers.get_view("Server-Timing");
    CHECK(hdr.contains("sql;dur="));
    CHECK(hdr.contains("total;dur="));
}
