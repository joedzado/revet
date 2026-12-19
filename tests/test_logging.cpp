// Logging: the level filters, and messages carry their tag and formatted text.
#include <catch2/catch_test_macros.hpp>
#include <cstdio>
#include <fcntl.h>
#include <fstream>
#include <functional>
#include <revet/log.hpp>
#include <sstream>
#include <string>
#include <unistd.h>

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
