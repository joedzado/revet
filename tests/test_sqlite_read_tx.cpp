// Handle::read_tx runs a group of reads in one transaction. These tests check that the group sees
// one snapshot, and that the transaction never catches a write or outlives the call.
#ifndef REVET_DB_SQLITE
#define REVET_DB_SQLITE
#endif
#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <revet/db/common.hpp>
#include <revet/db/sqlite.hpp>
#include <revet/task.hpp>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {

using db::sqlite::Pool;
using Read = db::sqlite::Handle<db::Read>;
using Write = db::sqlite::Handle<db::Write>;

// A database with a table t of three rows, all 0.
struct Fixture {
    static auto fresh(const std::string& suffix) -> std::string {
        const auto p = std::filesystem::temp_directory_path() / ("revet_sqlite_read_tx_test" + suffix + ".db");
        for (const char* extra : {"", "-wal", "-shm", "-journal"}) {
            std::filesystem::remove(p.string() + extra);
        }
        return p.string();
    }
    std::string path;
    Pool pool;
    explicit Fixture(const std::string& suffix = "") : path(fresh(suffix)), pool(path, 3) {
        Write w(pool);
        w.exec("create table t (v integer)");
        w.exec("insert into t values (0), (0), (0)");
    }
    // What another connection sees, so only what is committed.
    [[nodiscard]] auto committed(const std::string& where) const -> long long {
        Pool other(path, 1);
        return Read(other).scalar<long long>("select count(*) from t where " + where).value_or(-1);
    }
    void insert_elsewhere(int v) {
        std::thread([&] -> void { Write(pool).exec("insert into t values (?)", v); }).join();
    }
};

auto count(const Read& h) -> long long {
    return h.scalar<long long>("select count(*) from t").value_or(-1);
}
auto in_transaction(const Read& h) -> bool {
    // Not native(): that ends the transaction. A second BEGIN fails inside one.
    try {
        (void)h.query("begin");
    } catch (const std::runtime_error&) {
        return true;
    }
    (void)h.query("commit");
    return false;
}

template<typename H, typename Fn>
concept CanReadTx = requires(const H& h, Fn fn) { h.read_tx(fn); };
// Held across a wait, the snapshot would let the log grow, so a coroutine does not compile.
static_assert(CanReadTx<Read, int (*)()> && CanReadTx<Read, void (*)()>);
static_assert(!CanReadTx<Read, web::Task<int> (*)()> && !CanReadTx<Read, web::Task<void> (*)()>);
static_assert(!CanReadTx<Write, int (*)()>);

} // namespace

TEST_CASE("read_tx: the reads see one snapshot, and the next read sees the write", "[sqlite]") {
    Fixture f;
    const Read r(f.pool);
    const auto [before, after] = r.read_tx([&] -> std::pair<long long, long long> {
        const auto first = count(r);
        f.insert_elsewhere(1);
        return {first, count(r)};
    });
    CHECK(before == 3);
    CHECK(after == 3);
    CHECK(count(r) == 4);
    CHECK_FALSE(in_transaction(r));
}

TEST_CASE("read_tx: reads outside it always see a finished write", "[sqlite]") {
    Fixture f;
    const Read r(f.pool);
    CHECK(count(r) == 3);
    CHECK(count(r) == 3);
    f.insert_elsewhere(1);
    CHECK(count(r) == 4);
}

TEST_CASE("read_tx: ends when the function throws", "[sqlite]") {
    Fixture f;
    const Read r(f.pool);
    CHECK_THROWS_AS(r.read_tx([&] -> void {
        (void)count(r);
        throw std::out_of_range("x");
    }),
                    std::out_of_range);
    CHECK_FALSE(in_transaction(r));
}

TEST_CASE("read_tx: one inside another joins it", "[sqlite]") {
    Fixture f;
    const Read r(f.pool);
    r.read_tx([&] -> void {
        CHECK(count(r) == 3);
        const Read inner(f.pool); // same request, so the same connection
        inner.read_tx([&] -> void { CHECK(count(inner) == 3); });
        f.insert_elsewhere(1);
        CHECK(count(r) == 3); // the outer one is still open
    });
    CHECK(count(r) == 4);
}

TEST_CASE("read_tx: a write inside it is committed at once", "[sqlite]") {
    Fixture f;
    const Read r(f.pool);
    r.read_tx([&] -> void {
        CHECK(count(r) == 3);
        {
            Write w(f.pool);
            w.exec("insert into t values (1)");
            CHECK(f.committed("v = 1") == 1);
            db::sqlite::Transaction tx(w);
            w.exec("insert into t values (2)");
            tx.commit();
        }
        CHECK(f.committed("v = 2") == 1);
        CHECK(count(r) == 5);
        r.read_tx([&] -> void { CHECK(count(r) == 5); });
    });
    CHECK_FALSE(in_transaction(r));
}

TEST_CASE("read_tx: inside a write statement's rows, the write still commits", "[sqlite]") {
    Fixture f;
    const Write w(f.pool);
    const auto rows = w.query_map("update t set v = 9 returning v", [&](const db::sqlite::Columns& c) -> std::int64_t {
        const Read r(f.pool);
        r.read_tx([&] -> void {
            (void)count(r);
            (void)count(r);
        });
        return c.integer(0).value_or(-1);
    });
    CHECK(rows == std::vector<std::int64_t>{9, 9, 9});
    CHECK(f.committed("v = 9") == 3);
}

TEST_CASE("read_tx: inside a write transaction, it sees the writes and leaves them open", "[sqlite]") {
    Fixture f;
    Write w(f.pool);
    {
        const db::sqlite::Transaction tx(w);
        w.exec("insert into t values (1)");
        const Read r(f.pool);
        r.read_tx([&] -> void { CHECK(count(r) == 4); });
        CHECK(f.committed("v = 1") == 0);
    }
    CHECK(f.committed("v = 1") == 0); // rolled back, not committed by read_tx
}

TEST_CASE("read_tx: a raw connection taken inside it is not in a transaction", "[sqlite]") {
    Fixture f;
    const Read r(f.pool);
    r.read_tx([&] -> void {
        (void)count(r);
        CHECK(sqlite3_get_autocommit(r.native()) != 0);
    });
    CHECK(count(r) == 3);
}

TEST_CASE("read_tx: a pool connection taken inside it is not in a transaction", "[sqlite]") {
    Fixture f;
    const Read r(f.pool);
    r.read_tx([&] -> void {
        (void)count(r);
        sqlite3* const raw = f.pool.acquire();
        CHECK(sqlite3_get_autocommit(raw) != 0);
        f.pool.release(raw);
    });
    CHECK(count(r) == 3);
}

TEST_CASE("read_tx: a write through a raw connection taken before it is committed at once", "[sqlite]") {
    Fixture f;
    const auto write_raw = [&](const Read& r, sqlite3* raw, int v) -> void {
        r.read_tx([&] -> void {
            (void)count(r);
            const auto sql = "insert into t values (" + std::to_string(v) + ")";
            CHECK(sqlite3_exec(raw, sql.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK);
            CHECK(f.committed("v = " + std::to_string(v)) == 1);
        });
    };
    {
        const Read r(f.pool);
        write_raw(r, r.native(), 1);
    }
    {
        const Read r(f.pool);
        sqlite3* const raw = f.pool.acquire();
        write_raw(r, raw, 2);
        f.pool.release(raw);
    }
    // The next user of the connection groups its reads again.
    const Read r(f.pool);
    r.read_tx([&] -> void {
        CHECK(count(r) == 5);
        f.insert_elsewhere(3);
        CHECK(count(r) == 5);
    });
}

TEST_CASE("read_tx: the connection is not handed on while the function runs", "[sqlite]") {
    const Fixture f;
    Pool one(f.path, 1);
    std::optional<Read> r(one);
    std::jthread other;
    std::atomic<bool> taken{false};
    r->read_tx([&] -> void {
        (void)count(*r);
        r.reset(); // the last handle goes, inside its own read_tx
        other = std::jthread([&] -> void {
            const Read next(one);
            taken = true;
        });
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        CHECK_FALSE(taken);
    });
    other.join();
    CHECK(taken);
}

TEST_CASE("read_tx: statements prepared on a snapshot older than a schema change are dropped", "[sqlite]") {
    // SQLite prepares a stale statement again by itself, but not every engine does.
    db::sqlite::detail::Conn conn;
    REQUIRE(sqlite3_open(":memory:", &conn.db) == SQLITE_OK);
    const auto keep = [&](const char* sql) -> void {
        sqlite3_stmt* stmt = nullptr;
        REQUIRE(sqlite3_prepare_v2(conn.db, sql, -1, &stmt, nullptr) == SQLITE_OK);
        conn.stmts.sync();
        REQUIRE(conn.stmts.put(sql, stmt, false));
    };
    const auto kept = [&](const char* sql) -> bool {
        conn.stmts.sync();
        return conn.stmts.find(sql) != nullptr;
    };
    REQUIRE(conn.begin_read());
    keep("select 1");
    conn.end_read();
    CHECK(kept("select 1")); // no change: the cache is left alone

    REQUIRE(conn.begin_read());
    db::sqlite::detail::schema_generation().fetch_add(1); // another connection changes the schema
    keep("select 2");
    conn.end_read();
    CHECK_FALSE(kept("select 2"));
}

TEST_CASE("read_tx: an idle handle lets the write-ahead log be reused", "[sqlite]") {
    Fixture f;
    const Read r(f.pool);
    r.read_tx([&] -> void { CHECK(count(r) == 3); });
    CHECK(count(r) == 3);
    Pool writers(f.path, 1); // another pool on the file, as another process would be
    std::thread([&] -> void {
        for (int i = 0; i < 4000; ++i) {
            Write(writers).exec("insert into t values (?)", i);
        }
    }).join();
    CHECK(std::filesystem::file_size(f.path + "-wal") < 2ULL * 1000 * 4096); // SQLite reuses it every 1000 pages
}

TEST_CASE("read_tx: without a write-ahead log, an idle handle does not block a writer", "[sqlite]") {
    // Hooks are for every later pool, so this one acts on its own file only.
    db::sqlite::on_open([](sqlite3* c) -> void {
        if (std::string_view(sqlite3_db_filename(c, "main")).ends_with("_rollback.db")) {
            (void)sqlite3_exec(c, "pragma journal_mode = delete", nullptr, nullptr, nullptr);
        }
    });
    Fixture f("_rollback");
    const Read r(f.pool);
    if (db::sqlite::engine() == "turso") {
        SKIP("Turso always keeps a write-ahead log");
    }
    REQUIRE(r.query("pragma journal_mode").at(0).at(0) == "delete");
    r.read_tx([&] -> void { CHECK(count(r) == 3); });
    f.insert_elsewhere(1);
    CHECK(count(r) == 4);
}
