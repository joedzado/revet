// API keys on SQLite, through the same Pool/Handle API apps use.
#include <array>
#include <atomic>
#include <filesystem>
#include <revet/auth/api_keys.hpp>
#include <revet/db/sqlite.hpp>
#include <string>
#include <system_error>

namespace {

using W = db::sqlite::Handle<db::Write>;

// A fresh database file per test, removed afterwards with its WAL and SHM files.
struct DbFiles {
    std::string path;
    std::array<std::filesystem::path, 3> files; // the database, its WAL and SHM files
    explicit DbFiles(std::string p)
        : path(std::move(p)), files{std::filesystem::path(path), std::filesystem::path(path + "-wal"),
                                    std::filesystem::path(path + "-shm")} {
        remove_all();
    }
    ~DbFiles() {
        remove_all();
    }
    DbFiles(const DbFiles&) = delete;
    DbFiles(DbFiles&&) = delete;
    auto operator=(const DbFiles&) -> DbFiles& = delete;
    auto operator=(DbFiles&&) -> DbFiles& = delete;

private:
    void remove_all() const noexcept {
        for (const auto& f : files) {
            std::error_code ec; // a missing file is fine
            std::filesystem::remove(f, ec);
        }
    }
};

auto unique_path() -> std::string {
    static std::atomic<int> seq{0};
    return "/tmp/revet_api_keys_" + std::to_string(seq++) + ".db";
}

struct KeyDb {
    DbFiles files{unique_path()};
    db::sqlite::Pool pool{files.path, 2};
    KeyDb() {
        W w(pool);
        web::auth::api_keys::create_schema(w);
    }
    static auto available() -> bool {
        return true;
    }
    auto handle() -> W {
        return W(pool);
    }
    auto open() {
        return [this] -> W { return handle(); };
    }
};

} // namespace

#include "auth_api_keys_cases.hpp"

namespace ak = web::auth::api_keys;

TEST_CASE("api_keys: create_schema adds the owner column to a table made before owners", "[auth][db]") {
    const DbFiles files{unique_path()};
    db::sqlite::Pool pool{files.path, 1};
    W h(pool);
    h.exec("CREATE TABLE revet_api_keys (id TEXT PRIMARY KEY, name TEXT NOT NULL, secret_hash TEXT NOT NULL,"
           " scopes TEXT NOT NULL, created_at BIGINT NOT NULL, expires_at BIGINT, last_used_at BIGINT,"
           " last_used_ip TEXT, revoked_at BIGINT)");
    const std::string secret(ak::detail::k_secret_len, 'q');
    h.exec("INSERT INTO revet_api_keys (id, name, secret_hash, scopes, created_at) VALUES (?, ?, ?, ?, ?)",
           std::string("0123456789ab"), std::string("old"), ak::detail::hash_secret(secret), std::string("a"), 1LL);
    ak::create_schema(h);
    ak::create_schema(h); // idempotent
    const auto k = ak::verify(h, "rvk_0123456789ab_" + secret);
    REQUIRE(k.has_value());
    REQUIRE(k.value().owner.empty());
    REQUIRE(ak::list(h, "").size() == 1);
}
