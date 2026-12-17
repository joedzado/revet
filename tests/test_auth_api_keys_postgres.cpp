// API keys on Postgres. Skipped unless REVET_TEST_PG_URL is set, for example:
//   REVET_TEST_PG_URL=postgres://postgres:pw@127.0.0.1:55432/revet_test
// Drops and recreates revet_api_keys for each test (the last one is left behind), so use a throwaway database.
#include <cstdlib>
#include <revet/auth/api_keys.hpp>
#include <revet/db/postgres.hpp>

namespace {

using W = db::postgres::Handle<db::Write>;

struct KeyDb {
    db::postgres::Pool pool{std::getenv("REVET_TEST_PG_URL"), 4};
    KeyDb() {
        W w(pool);
        w.exec("DROP TABLE IF EXISTS revet_api_keys");
        web::auth::api_keys::create_schema(w);
        web::auth::api_keys::create_schema(w); // idempotent
    }
    ~KeyDb() = default;
    KeyDb(const KeyDb&) = delete;
    KeyDb(KeyDb&&) = delete;
    auto operator=(const KeyDb&) -> KeyDb& = delete;
    auto operator=(KeyDb&&) -> KeyDb& = delete;
    static auto available() -> bool {
        return std::getenv("REVET_TEST_PG_URL") != nullptr;
    }
    auto handle() -> W {
        return {pool};
    }
    auto open() {
        return [this] -> W { return handle(); };
    }
};

} // namespace

#include "auth_api_keys_cases.hpp"
