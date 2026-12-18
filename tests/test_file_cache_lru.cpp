#include <catch2/catch_test_macros.hpp>
#include <cstddef>
#include <cstdint>
#include <revet/web.hpp>
#include <string>

namespace {

// Bytes gzip cannot shrink, so a file costs exactly its size.
auto noise(std::uint32_t seed, std::size_t size) -> std::string {
    std::string out(size, '\0');
    std::uint32_t x = seed;
    for (auto& c : out) {
        x = (x * 1664525U) + 1013904223U;
        c = static_cast<char>(x >> 24U);
    }
    return out;
}

auto put(const std::string& path, std::uint32_t seed) -> bool {
    std::string raw = noise(seed, 1000);
    return static_cast<bool>(web::detail::FileCache::instance().store(path, 1000, 1, raw));
}

auto kept(const std::string& path) -> bool {
    return static_cast<bool>(web::detail::FileCache::instance().find(path, 1000, 1));
}

struct Limit {
    std::size_t saved = web::config::file_cache_bytes();
    explicit Limit(std::size_t bytes) {
        web::detail::FileCache::instance().clear();
        web::config::file_cache_bytes(bytes);
    }
    ~Limit() {
        web::config::file_cache_bytes(saved);
        web::detail::FileCache::instance().clear();
    }
    Limit(const Limit&) = delete;
    auto operator=(const Limit&) -> Limit& = delete;
    Limit(Limit&&) = delete;
    auto operator=(Limit&&) -> Limit& = delete;
};

} // namespace

TEST_CASE("file cache: a full cache drops the file used longest ago", "[static][cache]") {
    const Limit limit(2500);
    REQUIRE(put("/a", 1));
    REQUIRE(put("/b", 2));
    REQUIRE(kept("/a"));
    REQUIRE(put("/c", 3));
    CHECK(kept("/a"));
    CHECK_FALSE(kept("/b"));
    CHECK(kept("/c"));
    CHECK(web::detail::FileCache::instance().find("/a", 1000, 1)->raw == noise(1, 1000));
}

TEST_CASE("file cache: storing a file again counts as a use", "[static][cache]") {
    const Limit limit(2500);
    REQUIRE(put("/a", 1));
    REQUIRE(put("/b", 2));
    REQUIRE(put("/a", 4));
    REQUIRE(put("/c", 3));
    CHECK(kept("/a"));
    CHECK_FALSE(kept("/b"));
    CHECK(web::detail::FileCache::instance().find("/a", 1000, 1)->raw == noise(4, 1000));
}

TEST_CASE("file cache: a file larger than the limit leaves the others in place", "[static][cache]") {
    const Limit limit(2500);
    REQUIRE(put("/a", 1));
    REQUIRE(put("/b", 2));
    std::string big = noise(9, 3000);
    CHECK_FALSE(static_cast<bool>(web::detail::FileCache::instance().store("/big", 3000, 1, big)));
    CHECK(big == noise(9, 3000));
    CHECK(kept("/a"));
    CHECK(kept("/b"));
}

TEST_CASE("file cache: a file that needs the whole limit drops every other", "[static][cache]") {
    const Limit limit(2500);
    REQUIRE(put("/a", 1));
    REQUIRE(put("/b", 2));
    std::string wide = noise(7, 2400);
    REQUIRE(static_cast<bool>(web::detail::FileCache::instance().store("/wide", 2400, 1, wide)));
    CHECK_FALSE(kept("/a"));
    CHECK_FALSE(kept("/b"));
    CHECK(static_cast<bool>(web::detail::FileCache::instance().find("/wide", 2400, 1)));
}
