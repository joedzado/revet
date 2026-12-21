// Logging: the level filters, and messages carry their tag and formatted text.
#include <array>
#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <csignal>
#include <cstdio>
#include <fcntl.h>
#include <fstream>
#include <functional>
#include <revet/log.hpp>
#include <revet/thread_pool.hpp>
#include <revet/web.hpp>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace {
// Everything written to stderr while `body` runs.
auto stderr_of(const std::function<void()>& body) -> std::string {
    (void)std::fflush(stderr);
    const std::string path = "/tmp/revet_log_test_" + std::to_string(::getpid());
    const int fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0600); // NOLINT(*-vararg)
    REQUIRE(fd >= 0);
    const int saved = ::dup(STDERR_FILENO);
    REQUIRE(::dup2(fd, STDERR_FILENO) >= 0);
    body();
    (void)std::fflush(stderr);
    REQUIRE(::dup2(saved, STDERR_FILENO) >= 0);
    ::close(saved);
    ::close(fd);
    const std::ifstream in(path);
    std::stringstream ss;
    ss << in.rdbuf();
    (void)std::remove(path.c_str());
    return ss.str();
}

struct LevelScope {
    explicit LevelScope(web::log::Level l) {
        web::log::set_level(l);
    }
    LevelScope(const LevelScope&) = delete;
    auto operator=(const LevelScope&) -> LevelScope& = delete;
    LevelScope(LevelScope&&) = delete;
    auto operator=(LevelScope&&) -> LevelScope& = delete;
    ~LevelScope() {
        web::log::set_level(web::log::Level::INFO);
    }
};
} // namespace

TEST_CASE("log: set_level round-trips", "[logging]") {
    for (const auto l : {web::log::Level::DEBUG, web::log::Level::INFO, web::log::Level::ERROR}) {
        const LevelScope scope(l);
        CHECK(web::log::get_level() == l);
    }
}

TEST_CASE("log: messages below the level are dropped", "[logging]") {
    {
        const LevelScope scope(web::log::Level::INFO);
        const auto out = stderr_of([] -> void {
            web::log::debug("dbg-hidden");
            web::log::info("info-shown");
        });
        CHECK_FALSE(out.contains("dbg-hidden"));
        CHECK(out.contains("info-shown"));
    }
    {
        const LevelScope scope(web::log::Level::ERROR);
        const auto out = stderr_of([] -> void {
            web::log::warn("warn-hidden");
            web::log::error("error-shown");
        });
        CHECK_FALSE(out.contains("warn-hidden"));
        CHECK(out.contains("error-shown"));
    }
}

TEST_CASE("log: level, tag and formatted text appear in the line", "[logging]") {
    const LevelScope scope(web::log::Level::DEBUG);
    const auto out = stderr_of([] -> void {
        web::log::info<web::log::tags::ROUTES>("method: {}, path: {}", "GET", "/users");
        web::log::warn<web::log::tags::DB>("rows: {}", 100);
    });
    CHECK(out.contains("INFO"));
    CHECK(out.contains("method: GET, path: /users"));
    CHECK(out.contains("WARN"));
    CHECK(out.contains("rows: 100"));
}

TEST_CASE("log::init_from_env accepts case-insensitive LOG_LEVEL", "[logging]") {
    const auto prev = web::log::get_level();
    ::setenv("LOG_LEVEL", "ERROR", 1);
    web::log::init_from_env();
    CHECK(web::log::get_level() == web::log::Level::ERROR);
    ::setenv("LOG_LEVEL", "Debug", 1);
    web::log::init_from_env();
    CHECK(web::log::get_level() == web::log::Level::DEBUG);
    ::unsetenv("LOG_LEVEL");
    web::log::set_level(prev);
}

namespace {
// Points stderr at a pipe nobody reads, as when the log collector has died: every write fails with EPIPE.
class DeadStderr {
public:
    DeadStderr() : saved_(::dup(STDERR_FILENO)), old_(std::signal(SIGPIPE, SIG_IGN)) {
        std::array<int, 2> fds{};
        REQUIRE(::pipe(fds.data()) == 0);
        ::close(fds[0]);
        ::dup2(fds[1], STDERR_FILENO);
        ::close(fds[1]);
    }
    ~DeadStderr() {
        ::dup2(saved_, STDERR_FILENO);
        ::close(saved_);
        std::clearerr(stderr);
        (void)std::signal(SIGPIPE, old_);
    }
    DeadStderr(const DeadStderr&) = delete;
    auto operator=(const DeadStderr&) -> DeadStderr& = delete;
    DeadStderr(DeadStderr&&) = delete;
    auto operator=(DeadStderr&&) -> DeadStderr& = delete;

private:
    int saved_;
    void (*old_)(int);
};
} // namespace

TEST_CASE("logging to a dead stderr does not throw", "[logging]") {
    bool threw = false;
    {
        const DeadStderr dead;
        try {
            web::log::error("nobody reads this");
        } catch (...) {
            threw = true;
        }
    }
    CHECK_FALSE(threw);
}

TEST_CASE("a failing task with a dead stderr does not end the process", "[logging]") {
    std::atomic<bool> ran_after{false};
    {
        const DeadStderr dead;
        WorkerPool pool(1);
        pool.submit([] -> void { throw std::runtime_error("task failed"); });
        pool.submit([&] -> void { ran_after = true; });
    } // joins
    CHECK(ran_after);
}

TEST_CASE("a throwing handler still answers 500 when stderr is dead", "[logging]") {
    const std::vector<web::Route> routes = {
        {.path = "/",
         .get = [](const auto&) -> web::Response { throw std::runtime_error("handler failed"); },
         .post = {}}};
    std::array<int, 2> fds{};
    REQUIRE(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds.data()) == 0);
    const std::string_view request = "GET / HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n";
    REQUIRE(std::cmp_equal(::send(fds[1], request.data(), request.size(), 0), request.size()));
    bool threw = false;
    {
        const DeadStderr dead;
        try {
            web::on_client(fds[0], routes);
        } catch (...) {
            threw = true;
        }
    }
    CHECK_FALSE(threw);
    std::array<char, 256> buf{};
    const ssize_t n = ::recv(fds[1], buf.data(), buf.size(), MSG_DONTWAIT);
    CHECK(std::string_view(buf.data(), n > 0 ? static_cast<std::size_t>(n) : 0).starts_with("HTTP/1.1 500"));
    ::close(fds[1]);
}
