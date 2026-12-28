// A Handle belongs to the request that took it. While an async handler is suspended with one open,
// its request thread serves other requests, and those must not be given the same connection.
#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <revet/db/sqlite.hpp>
#include <revet/thread_pool.hpp>
#include <revet/web.hpp>
#include <semaphore>
#include <string>
#include <unistd.h>

// Handlers take the request by reference (web::AsyncHandler); run_async_handler keeps it alive across
// suspensions, and each test waits for its coroutine before captured locals go out of scope.
// NOLINTBEGIN(cppcoreguidelines-avoid-reference-coroutine-parameters,cppcoreguidelines-avoid-capturing-lambda-coroutines)

namespace {

namespace fs = std::filesystem;
using ReadHandle = db::sqlite::Handle<db::Read>;
using WriteHandle = db::sqlite::Handle<db::Write>;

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

struct TempDir {
    fs::path path = fs::temp_directory_path() / ("revet_async_lease_" + std::to_string(::getpid()));

    TempDir() {
        fs::remove_all(path);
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

// Starts handler on this thread, as a request thread does. Returns once it suspends.
void start(const web::AsyncHandler& handler, std::binary_semaphore& finished) {
    web::dispatch_async(std::make_shared<const web::Request>(), handler, {},
                        [&finished](const web::Response& /*unused*/) -> void { finished.release(); });
}

} // namespace

TEST_CASE("sqlite: a suspended handler's connection is not given to the next request on its thread",
          "[db][sqlite][async]") {
    const TempDir dir;
    db::sqlite::Pool pool((dir.path / "app.db").string(), 2);
    const IoPool io;
    std::binary_semaphore resume(0);
    std::binary_semaphore finished(0);
    const sqlite3* first = nullptr;
    const sqlite3* second = nullptr;

    const web::AsyncHandler suspended = [&](const web::Request& /*unused*/) -> web::Task<web::Response> {
        const ReadHandle h(pool);
        first = h.native();
        co_await web::run_on_io([&] -> void { resume.acquire(); });
        co_return web::Response{};
    };
    start(suspended, finished);
    {
        const ReadHandle h(pool);
        second = h.native();
    }
    resume.release();
    finished.acquire();

    REQUIRE(first != nullptr);
    CHECK(first != second);
}

TEST_CASE("sqlite: a suspended handler's rollback keeps the next request's write", "[db][sqlite][async]") {
    const TempDir dir;
    db::sqlite::Pool pool((dir.path / "app.db").string(), 2);
    WriteHandle(pool).exec("CREATE TABLE t (who TEXT NOT NULL)");
    const IoPool io;
    std::binary_semaphore inserted(0);
    std::binary_semaphore wrote(0);
    std::binary_semaphore finished(0);

    const web::AsyncHandler rolls_back = [&](const web::Request& /*unused*/) -> web::Task<web::Response> {
        WriteHandle h(pool);
        const db::sqlite::Transaction tx(h);
        co_await h.async_exec("INSERT INTO t VALUES ('suspended')");
        // The other request may have to wait for this transaction, so stop waiting for it after a while.
        co_await web::run_on_io([&] -> void {
            inserted.release();
            (void)wrote.try_acquire_for(std::chrono::milliseconds(300));
        });
        co_return web::Response{}; // no commit
    };
    start(rolls_back, finished);
    inserted.acquire();
    WriteHandle(pool).exec("INSERT INTO t VALUES ('next')");
    wrote.release();
    finished.acquire();

    const ReadHandle h(pool);
    CHECK(h.scalar<std::int64_t>("SELECT count(*) FROM t WHERE who = 'next'") == 1);
    CHECK(h.scalar<std::int64_t>("SELECT count(*) FROM t WHERE who = 'suspended'") == 0);
}

TEST_CASE("sqlite: a suspended handler's write lock makes the next writer wait", "[db][sqlite][async]") {
    const TempDir dir;
    db::sqlite::Pool pool((dir.path / "app.db").string(), 2);
    const IoPool io;
    std::atomic<bool> releasing{false};
    std::binary_semaphore acquired(0);
    std::binary_semaphore finished(0);

    const web::AsyncHandler suspended = [&](const web::Request& /*unused*/) -> web::Task<web::Response> {
        const WriteHandle h(pool);
        // The next writer is blocked by this write lock until it ends, so stop waiting for it after a while.
        co_await web::run_on_io([&] -> void { (void)acquired.try_acquire_for(std::chrono::milliseconds(300)); });
        releasing = true;
        co_return web::Response{};
    };
    start(suspended, finished);
    bool next_writer_saw_release = false;
    {
        const WriteHandle h(pool);
        next_writer_saw_release = releasing.load();
    }
    acquired.release();
    finished.acquire();

    CHECK(next_writer_saw_release);
}

TEST_CASE("sqlite: a handler can open a nested write handle after it resumes", "[db][sqlite][async]") {
    const TempDir dir;
    db::sqlite::Pool pool((dir.path / "app.db").string(), 2);
    const IoPool io;
    std::binary_semaphore finished(0);

    const web::AsyncHandler suspends = [&](const web::Request& /*unused*/) -> web::Task<web::Response> {
        const WriteHandle h(pool);
        co_await web::run_on_io([] -> void {});
        {
            // Re-enters the handler's own write lock, now held from an I/O thread.
            const WriteHandle nested(pool);
        }
        co_return web::Response{};
    };
    start(suspends, finished);
    const bool done = finished.try_acquire_for(std::chrono::seconds(2));
    if (!done) {
        pool.release_write(); // free the stuck handler so the test can end
        finished.acquire();
    }
    CHECK(done);
}

TEST_CASE("sqlite: a handler's nested handle after it resumes gets its own connection back", "[db][sqlite][async]") {
    const TempDir dir;
    db::sqlite::Pool pool((dir.path / "app.db").string(), 2);
    const IoPool io;
    std::binary_semaphore finished(0);
    const sqlite3* first = nullptr;
    const sqlite3* second = nullptr;

    const web::AsyncHandler suspends = [&](const web::Request& /*unused*/) -> web::Task<web::Response> {
        const ReadHandle h(pool);
        first = h.native();
        co_await web::run_on_io([] -> void {});
        {
            // After the resume, the handler's own request id is recognised again, so the nested
            // handle reuses this request's connection instead of blocking or deadlocking.
            const ReadHandle nested(pool);
            second = nested.native();
        }
        co_return web::Response{};
    };
    start(suspends, finished);
    finished.acquire();

    REQUIRE(first != nullptr);
    CHECK(first == second);
}

// NOLINTEND(cppcoreguidelines-avoid-reference-coroutine-parameters,cppcoreguidelines-avoid-capturing-lambda-coroutines)
