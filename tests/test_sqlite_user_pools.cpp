#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <revet/db/sqlite_user_pools.hpp>
#include <revet/multi_user.hpp>
#include <stdexcept>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <type_traits>
#include <vector>

#include "codegen/per_user_expected/resources.hpp"

namespace {

namespace fs = std::filesystem;

struct TempDir {
    fs::path path;

    TempDir() {
        static std::atomic<std::uint64_t> seq{0};
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path = fs::temp_directory_path() / ("revet_user_pools_" + std::to_string(stamp) + "_" + std::to_string(seq++));
        fs::create_directories(path);
    }

    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }

    TempDir(const TempDir&) = delete;
    auto operator=(const TempDir&) -> TempDir& = delete;
    TempDir(TempDir&&) = delete;
    auto operator=(TempDir&&) -> TempDir& = delete;
};

struct EnvGuard {
    std::string name;
    bool had_old = false;
    std::string old_value;

    EnvGuard(std::string var_name, const char* value) : name(std::move(var_name)) {
        if (const char* prev = std::getenv(name.c_str()); prev != nullptr) {
            had_old = true;
            old_value = prev;
        }
        if (value != nullptr) {
            (void)::setenv(name.c_str(), value, 1);
        } else {
            (void)::unsetenv(name.c_str());
        }
    }

    ~EnvGuard() {
        if (had_old) {
            (void)::setenv(name.c_str(), old_value.c_str(), 1);
        } else {
            (void)::unsetenv(name.c_str());
        }
    }

    EnvGuard(const EnvGuard&) = delete;
    auto operator=(const EnvGuard&) -> EnvGuard& = delete;
    EnvGuard(EnvGuard&&) = delete;
    auto operator=(EnvGuard&&) -> EnvGuard& = delete;
};

void create_items_schema(db::sqlite::Handle<db::Write>& w) {
    w.exec("CREATE TABLE IF NOT EXISTS items ("
           " id INTEGER PRIMARY KEY AUTOINCREMENT,"
           " val TEXT NOT NULL)");
}

} // namespace

TEST_CASE("sqlite user pools: uniform per-user paths with 0700 directories", "[db][sqlite][multi_user]") {
    const TempDir dir;
    const fs::path base = dir.path / "app.db";

    db::sqlite::UserPools pools(base.string(), 2, 8);
    pools.set_init(create_items_schema);

    REQUIRE(pools.path_for("alice") == dir.path / "users" / "alice" / "app.db");
    REQUIRE(pools.path_for("second") == dir.path / "users" / "second" / "app.db");
    REQUIRE(pools.base_path() == base);

    {
        auto w = pools.handle_for<db::Write>("alice");
        w.exec("INSERT INTO items (val) VALUES (?)", std::string("alice_row"));
    }

    {
        const auto second_r = pools.handle_for<db::Read>("second");
        REQUIRE(second_r.scalar<std::int64_t>("SELECT COUNT(*) FROM items").value_or(-1) == 0);
    }

    REQUIRE(fs::exists(dir.path / "users" / "alice" / "app.db"));
    REQUIRE(fs::exists(dir.path / "users" / "second" / "app.db"));

    struct stat users_st{};
    REQUIRE(::stat((dir.path / "users").c_str(), &users_st) == 0);
    REQUIRE((users_st.st_mode & 0777) == 0700);

    struct stat user_st{};
    REQUIRE(::stat((dir.path / "users" / "second").c_str(), &user_st) == 0);
    REQUIRE((user_st.st_mode & 0777) == 0700);
}

TEST_CASE("sqlite user pools: cross-user write and read isolation", "[db][sqlite][multi_user]") {
    const TempDir dir;
    db::sqlite::UserPools pools((dir.path / "data.db").string(), 2, 8);
    pools.set_init(create_items_schema);

    {
        auto w = pools.handle_for<db::Write>("alpha");
        w.exec("INSERT INTO items (val) VALUES (?)", std::string("alpha_only"));
    }
    {
        auto w = pools.handle_for<db::Write>("beta");
        w.exec("INSERT INTO items (val) VALUES (?)", std::string("beta_1"));
        w.exec("INSERT INTO items (val) VALUES (?)", std::string("beta_2"));
    }

    REQUIRE(pools.handle_for<db::Read>("alpha").scalar<std::int64_t>("SELECT COUNT(*) FROM items").value_or(-1) == 1);
    REQUIRE(pools.handle_for<db::Read>("alpha").scalar<std::string>("SELECT val FROM items").value_or("") ==
            "alpha_only");
    REQUIRE(pools.handle_for<db::Read>("beta").scalar<std::int64_t>("SELECT COUNT(*) FROM items").value_or(-1) == 2);
    REQUIRE(pools.handle_for<db::Read>("gamma").scalar<std::int64_t>("SELECT COUNT(*) FROM items").value_or(-1) == 0);
}

TEST_CASE("sqlite user pools: current() follows ScopedUser and throws when unset", "[db][sqlite][multi_user]") {
    const TempDir dir;
    db::sqlite::UserPools pools((dir.path / "data.db").string(), 2, 8);
    pools.set_init(create_items_schema);

    REQUIRE_THROWS_AS((void)pools.current<db::Read>(), std::runtime_error);

    {
        const web::user::ScopedUser scope("user_one");
        auto w = pools.current<db::Write>();
        w.exec("INSERT INTO items (val) VALUES (?)", std::string("one"));
    }

    {
        const web::user::ScopedUser scope("user_two");
        REQUIRE(pools.current<db::Read>().scalar<std::int64_t>("SELECT COUNT(*) FROM items").value_or(-1) == 0);
    }

    {
        const web::user::ScopedUser scope("user_one");
        REQUIRE(pools.current<db::Read>().scalar<std::string>("SELECT val FROM items").value_or("") == "one");
    }

    REQUIRE_THROWS_AS((void)pools.current<db::Read>(), std::runtime_error);
}

TEST_CASE("sqlite user pools: init hook runs once and retries after throw", "[db][sqlite][multi_user]") {
    const TempDir dir;
    db::sqlite::UserPools pools((dir.path / "data.db").string(), 2, 8);
    std::atomic<int> calls{0};

    pools.set_init([&](db::sqlite::Handle<db::Write>& w) -> void {
        if (++calls == 1) {
            throw std::runtime_error("boom");
        }
        create_items_schema(w);
    });

    REQUIRE_THROWS_AS((void)pools.pool_for("retry_user"), std::runtime_error);
    REQUIRE(pools.open_pool_count() == 0);

    auto p1 = pools.pool_for("retry_user");
    auto p2 = pools.pool_for("retry_user");
    REQUIRE(p1 == p2);
    REQUIRE(calls == 2);
    REQUIRE(pools.open_pool_count() == 1);
}

TEST_CASE("sqlite user pools: bounded LRU eviction promotes recent user and keeps active Handle alive",
          "[db][sqlite][multi_user]") {
    const TempDir dir;
    constexpr std::size_t k_max_open = 3;
    db::sqlite::UserPools pools((dir.path / "data.db").string(), 2, k_max_open);
    std::atomic<int> init_calls{0};
    pools.set_init([&](db::sqlite::Handle<db::Write>& h) {
        init_calls.fetch_add(1);
        create_items_schema(h);
    });
    REQUIRE(pools.max_open_pools() == k_max_open);

    // Touch u0 after u1 and u2 so u1 (not u0) is LRU and gets evicted when u3 opens.
    const auto p0 = pools.pool_for("u0");
    (void)pools.pool_for("u1");
    (void)pools.pool_for("u2");
    REQUIRE(pools.pool_for("u0") == p0);
    (void)pools.pool_for("u3");
    REQUIRE(pools.open_pool_count() == k_max_open);
    REQUIRE(pools.pool_for("u0") == p0); // u0 survived because it was promoted

    {
        auto held_w = pools.handle_for<db::Write>("u0");
        held_w.exec("INSERT INTO items (val) VALUES (?)", std::string("before_evict"));

        for (int i = 1; i < 10; ++i) {
            auto w = pools.handle_for<db::Write>("u" + std::to_string(i));
            w.exec("INSERT INTO items (val) VALUES (?)", "v" + std::to_string(i));
            REQUIRE(pools.open_pool_count() <= k_max_open);
        }

        // u0 has been evicted from the LRU cache, yet held_w owns a shared_ptr<Pool>.
        REQUIRE(pools.open_pool_count() == k_max_open);
        held_w.exec("INSERT INTO items (val) VALUES (?)", std::string("after_evict"));
    }

    const auto reopened = pools.handle_for<db::Read>("u0");
    REQUIRE(reopened.scalar<std::int64_t>("SELECT COUNT(*) FROM items").value_or(-1) == 2);
    REQUIRE(pools.open_pool_count() <= k_max_open);
    REQUIRE(init_calls.load() > 3);
}

TEST_CASE("sqlite user pools: evict and evict_all safe with active handles", "[db][sqlite][multi_user]") {
    const TempDir dir;
    db::sqlite::UserPools pools((dir.path / "data.db").string(), 2, 8);
    pools.set_init(create_items_schema);

    {
        auto wa = pools.handle_for<db::Write>("ua");
        auto wb = pools.handle_for<db::Write>("ub");
        wa.exec("INSERT INTO items (val) VALUES (?)", std::string("a1"));
        wb.exec("INSERT INTO items (val) VALUES (?)", std::string("b1"));

        pools.evict("ua");
        pools.evict("missing");
        REQUIRE(pools.open_pool_count() == 1);
        wa.exec("INSERT INTO items (val) VALUES (?)", std::string("a2"));

        pools.evict_all();
        REQUIRE(pools.open_pool_count() == 0);
        wb.exec("INSERT INTO items (val) VALUES (?)", std::string("b2"));
    }

    REQUIRE(pools.handle_for<db::Read>("ua").scalar<std::int64_t>("SELECT COUNT(*) FROM items").value_or(-1) == 2);
    REQUIRE(pools.handle_for<db::Read>("ub").scalar<std::int64_t>("SELECT COUNT(*) FROM items").value_or(-1) == 2);
}

TEST_CASE("sqlite user pools: list_users returns sorted valid users and ignores invalid dirs",
          "[db][sqlite][multi_user]") {
    const TempDir dir;
    db::sqlite::UserPools pools((dir.path / "data.db").string(), 2, 8);
    pools.set_init(create_items_schema);

    (void)pools.handle_for<db::Read>("zulu");
    (void)pools.handle_for<db::Read>("alpha");
    (void)pools.handle_for<db::Read>("bravo");

    // Invalid directory name and directory missing the DB file should be ignored.
    const fs::path invalid_dir = dir.path / "users" / "BadName";
    fs::create_directories(invalid_dir);
    {
        const db::sqlite::Pool junk((invalid_dir / "data.db").string(), 1);
        (void)junk;
    }
    fs::create_directories(dir.path / "users" / "emptyuser");

    const auto users = pools.list_users();
    REQUIRE(users == std::vector<std::string>{"alpha", "bravo", "zulu"});
}

TEST_CASE("sqlite user pools: db::sqlite::backup writes readable backup", "[db][sqlite][multi_user]") {
    const TempDir dir;
    db::sqlite::UserPools pools((dir.path / "data.db").string(), 2, 8);
    pools.set_init(create_items_schema);

    {
        auto w = pools.handle_for<db::Write>("backup_u");
        w.exec("INSERT INTO items (val) VALUES (?)", std::string("persisted"));
    }

    const db::sqlite::BackupOptions opts{
        .dir = dir.path / "backups",
        .prefix = "backup_u",
        .keep = 4,
        .daily = false,
    };
    auto r = pools.handle_for<db::Read>("backup_u");
    const auto backup_path = db::sqlite::backup(r, opts);
    REQUIRE(backup_path.has_value());
    const fs::path& bpath = backup_path.value();
    REQUIRE(fs::exists(bpath));

    db::sqlite::Pool check(bpath.string(), 1);
    const db::sqlite::Handle<db::Read> verify(check);
    REQUIRE(verify.scalar<std::string>("SELECT val FROM items").value_or("") == "persisted");
}

TEST_CASE("sqlite user pools: env var resolution for base_path", "[db][sqlite][multi_user]") {
    const TempDir dir;
    const fs::path base = dir.path / "env_app.db";
    const EnvGuard db_env("REVET_TEST_UP_DB", base.c_str());

    db::sqlite::UserPools pools(db::sqlite::UserPoolOptions{
        .base_path = "env:REVET_TEST_UP_DB",
        .pool_size = 2,
        .max_open_pools = 4,
    });
    pools.set_init(create_items_schema);

    REQUIRE(pools.base_path() == base);
    REQUIRE(pools.path_for("guest") == dir.path / "users" / "guest" / "env_app.db");
}

TEST_CASE("sqlite user pools: invalid user ids and options throw without creating files", "[db][sqlite][multi_user]") {
    const TempDir dir;
    const fs::path base = dir.path / "safe.db";
    db::sqlite::UserPools pools(base.string(), 2, 4);

    for (const std::string_view bad : {"../escape", "Alice", "", "a/b"}) {
        REQUIRE_THROWS_AS((void)pools.path_for(bad), std::invalid_argument);
        REQUIRE_THROWS_AS((void)pools.pool_for(bad), std::invalid_argument);
        REQUIRE_THROWS_AS((void)pools.handle_for<db::Read>(bad), std::invalid_argument);
    }
    REQUIRE(!fs::exists(dir.path / "users"));

    REQUIRE_THROWS_AS(db::sqlite::UserPools(base.string(), 0, 4), std::invalid_argument);
    REQUIRE_THROWS_AS(db::sqlite::UserPools(base.string(), -1, 4), std::invalid_argument);
    REQUIRE_THROWS_AS(db::sqlite::UserPools(base.string(), 2, 0), std::invalid_argument);
    REQUIRE_THROWS_AS(db::sqlite::UserPools("", 2, 4), std::invalid_argument);
    REQUIRE_THROWS_AS(db::sqlite::UserPools((dir.path / "dir_only").string() + "/", 2, 4), std::invalid_argument);

    const EnvGuard missing_env("REVET_TEST_UP_UNSET", nullptr);
    REQUIRE_THROWS_AS(db::sqlite::UserPools("env:REVET_TEST_UP_UNSET", 2, 4), std::runtime_error);

    const std::shared_ptr<db::sqlite::Pool> null_pool;
    REQUIRE_THROWS_AS(db::sqlite::Handle<db::Read>(null_pool), std::invalid_argument);
}

TEST_CASE("sqlite user pools: multithreaded cold open, write, read, and eviction stress", "[db][sqlite][multi_user]") {
    const TempDir dir;
    constexpr int k_threads = 8;
    constexpr int k_users = 16;
    constexpr int k_rounds = 4;
    constexpr std::size_t k_max_open = 4;

    db::sqlite::UserPools pools((dir.path / "stress.db").string(), 2, k_max_open);
    std::atomic<int> init_runs{0};
    pools.set_init([&](db::sqlite::Handle<db::Write>& w) -> void {
        ++init_runs;
        create_items_schema(w);
    });

    std::atomic<bool> saw_zero{false};
    std::vector<std::thread> workers;
    workers.reserve(k_threads);
    for (int t = 0; t < k_threads; ++t) {
        workers.emplace_back([&, t] -> void {
            for (int r = 0; r < k_rounds; ++r) {
                for (int u = 0; u < k_users; ++u) {
                    const int idx = (u + t + r) % k_users;
                    const std::string user = "u" + std::to_string(idx);
                    {
                        auto w = pools.handle_for<db::Write>(user);
                        w.exec("INSERT INTO items (val) VALUES (?)",
                               "t" + std::to_string(t) + "_r" + std::to_string(r));
                    }
                    {
                        const auto rd = pools.handle_for<db::Read>(user);
                        if (rd.scalar<std::int64_t>("SELECT COUNT(*) FROM items").value_or(0) < 1) {
                            saw_zero.store(true, std::memory_order_relaxed);
                        }
                    }
                    if ((idx + r) % 7 == 0) {
                        pools.evict(user);
                    }
                }
            }
        });
    }
    for (auto& th : workers) {
        th.join();
    }

    REQUIRE(!saw_zero.load());

    REQUIRE(pools.open_pool_count() <= k_max_open);
    for (int u = 0; u < k_users; ++u) {
        const std::string user = "u" + std::to_string(u);
        const auto rd = pools.handle_for<db::Read>(user);
        REQUIRE(rd.scalar<std::int64_t>("SELECT COUNT(*) FROM items").value_or(-1) ==
                static_cast<std::int64_t>(k_threads * k_rounds));
    }
    REQUIRE(init_runs >= k_users);
}

TEST_CASE("sqlite user pools: generated per_user resources header compiles and matches types",
          "[db][sqlite][multi_user]") {
    static_assert(std::is_same_v<decltype(resources::db()), db::sqlite::Handle<db::Read>>);
    static_assert(std::is_same_v<decltype(resources::db<db::Write>()), db::sqlite::Handle<db::Write>>);
    static_assert(std::is_same_v<decltype(resources::db_for("alice")), db::sqlite::Handle<db::Read>>);
    static_assert(std::is_same_v<decltype(resources::db_for<db::Write>("alice")), db::sqlite::Handle<db::Write>>);
    static_assert(std::is_same_v<decltype(resources::db_pools()), db::sqlite::UserPools&>);
    static_assert(std::is_same_v<decltype(resources::notes_pools()), db::sqlite::UserPools&>);
    static_assert(std::is_same_v<decltype(resources::scratch()), db::sqlite::Handle<db::Read>>);
    static_assert(std::is_same_v<decltype(resources::shared()), db::sqlite::Handle<db::Read>>);
    static_assert(requires { resources::db_init([](db::sqlite::Handle<db::Write>&) -> void {}); });
    SUCCEED();
}

TEST_CASE("sqlite user pools: concurrent Read->Write upgrade avoids AB-BA deadlock", "[db][sqlite][multi_user]") {
    const TempDir dir;
    db::sqlite::UserPools pools((dir.path / "data.db").string(), 1, 4);
    pools.set_init(create_items_schema);

    std::vector<std::thread> workers;
    workers.reserve(4);
    for (int t = 0; t < 4; ++t) {
        workers.emplace_back([&, t] -> void {
            for (int i = 0; i < 20; ++i) {
                const auto r = pools.handle_for<db::Read>("shared_u");
                (void)r.scalar<std::int64_t>("SELECT COUNT(*) FROM items");
                auto w = pools.handle_for<db::Write>("shared_u");
                w.exec("INSERT INTO items (val) VALUES (?)", "t" + std::to_string(t) + "_" + std::to_string(i));
            }
        });
    }
    for (auto& th : workers) {
        th.join();
    }
    const auto r = pools.handle_for<db::Read>("shared_u");
    REQUIRE(r.scalar<std::int64_t>("SELECT COUNT(*) FROM items").value_or(-1) == 80);
}
