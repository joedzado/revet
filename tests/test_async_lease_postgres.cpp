// A Handle belongs to the request that took it. While an async handler is suspended with one open,
// its request thread serves other requests, and those must not be given the same connection. These
// are the Postgres versions of the SQLite async lease tests. Skipped unless REVET_TEST_PG_URL is set.
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <cstdlib>
#include <memory>
#include <revet/db/postgres.hpp>
#include <revet/thread_pool.hpp>
#include <revet/web.hpp>
#include <semaphore>

// Handlers take the request by reference (web::AsyncHandler); run_async_handler keeps it alive across
// suspensions, and each test waits for its coroutine before captured locals go out of scope.
// NOLINTBEGIN(cppcoreguidelines-avoid-reference-coroutine-parameters,cppcoreguidelines-avoid-capturing-lambda-coroutines)

namespace {

using WriteHandle = db::postgres::Handle<db::Write>;

struct IoPool {
    IoPool() {
        web::detail::io_pool() = std::make_unique<WorkerPool>(2);
        web::clear_middlewares();
    }
    ~IoPool() {
        web::detail::io_pool().reset();
    }
    IoPool(const IoPool&) = delete;
    auto operator=(const IoPool&) -> IoPool& = delete;
    IoPool(IoPool&&) = delete;
    auto operator=(IoPool&&) -> IoPool& = delete;
};

auto test_url() -> const char* {
    return std::getenv("REVET_TEST_PG_URL");
}

void require_pg() {
    if (test_url() == nullptr) {
        SKIP("REVET_TEST_PG_URL not set");
    }
}

// Starts handler on this thread, as a request thread does. Returns once it suspends.
void start(const web::AsyncHandler& handler, std::binary_semaphore& finished) {
    web::dispatch_async(std::make_shared<const web::Request>(), handler, {},
                        [&finished](const web::Response& /*unused*/) -> void { finished.release(); });
}

} // namespace

TEST_CASE("postgres: a suspended handler's connection is not given to the next request on its thread",
          "[db][postgres][async]") {
    require_pg();
    db::postgres::Pool pool(test_url(), 2);
    const IoPool io;
    std::binary_semaphore resume(0);
    std::binary_semaphore finished(0);
    long long first = 0;
    long long second = 0;

    const web::AsyncHandler suspended = [&](const web::Request& /*unused*/) -> web::Task<web::Response> {
        WriteHandle h(pool);
        first = h.scalar<long long>("select pg_backend_pid()").value_or(0);
        co_await web::run_on_io([&] -> void { resume.acquire(); });
        co_return web::Response{};
    };
    start(suspended, finished);
    {
        WriteHandle h(pool);
        second = h.scalar<long long>("select pg_backend_pid()").value_or(0);
    }
    resume.release();
    finished.acquire();

    REQUIRE(first != 0);
    CHECK(first != second);
}

TEST_CASE("postgres: a suspended handler's rollback keeps the next request's write", "[db][postgres][async]") {
    require_pg();
    db::postgres::Pool pool(test_url(), 2);
    const IoPool io;
    {
        WriteHandle setup(pool);
        setup.exec("drop table if exists e2e_async_lease");
        setup.exec("create table e2e_async_lease (who text not null)");
    }
    std::binary_semaphore inserted(0);
    std::binary_semaphore wrote(0);
    std::binary_semaphore finished(0);

    const web::AsyncHandler rolls_back = [&](const web::Request& /*unused*/) -> web::Task<web::Response> {
        WriteHandle h(pool);
        const db::postgres::Transaction tx(h);
        co_await h.async_exec("insert into e2e_async_lease values ('suspended')");
        // The other request may have to wait for this transaction, so stop waiting for it after a while.
        co_await web::run_on_io([&] -> void {
            inserted.release();
            (void)wrote.try_acquire_for(std::chrono::milliseconds(300));
        });
        co_return web::Response{}; // no commit
    };
    start(rolls_back, finished);
    inserted.acquire();
    {
        WriteHandle next(pool);
        next.exec("insert into e2e_async_lease values ('next')");
    }
    wrote.release();
    finished.acquire();

    long long kept = -1;
    long long rolled_back = -1;
    {
        WriteHandle h(pool);
        kept = h.scalar<long long>("select count(*) from e2e_async_lease where who = 'next'").value_or(-1);
        rolled_back = h.scalar<long long>("select count(*) from e2e_async_lease where who = 'suspended'").value_or(-1);
        h.exec("drop table if exists e2e_async_lease");
    }
    CHECK(kept == 1);
    CHECK(rolled_back == 0);
}

// NOLINTEND(cppcoreguidelines-avoid-reference-coroutine-parameters,cppcoreguidelines-avoid-capturing-lambda-coroutines)