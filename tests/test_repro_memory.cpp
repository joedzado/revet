// Counts live heap bytes, so it is its own program: the replaced operator new covers everything in it.
#include <algorithm>
#include <array>
#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <cstddef>
#include <cstdlib>
#include <new>
#include <revet/web.hpp>
#include <string>

namespace {
std::atomic<std::size_t> live{0}; // NOLINT(cppcoreguidelines-avoid-non-const-global-variables)
std::atomic<std::size_t> peak{0}; // NOLINT(cppcoreguidelines-avoid-non-const-global-variables)
constexpr std::size_t k_header = alignof(std::max_align_t) > 16 ? alignof(std::max_align_t) : 16;
} // namespace

// NOLINTBEGIN: a counting allocator is raw memory work
void* operator new(std::size_t n) {
    auto* p = static_cast<std::byte*>(std::malloc(n + k_header));
    if (p == nullptr) {
        throw std::bad_alloc();
    }
    *reinterpret_cast<std::size_t*>(p) = n;
    const std::size_t now = live.fetch_add(n) + n;
    for (std::size_t was = peak.load(); was < now && !peak.compare_exchange_weak(was, now);) {
    }
    return p + k_header;
}
void operator delete(void* p) noexcept {
    if (p != nullptr) {
        auto* start = static_cast<std::byte*>(p) - k_header;
        live.fetch_sub(*reinterpret_cast<std::size_t*>(start));
        std::free(start);
    }
}
void operator delete(void* p, std::size_t) noexcept {
    operator delete(p);
}
// NOLINTEND

TEST_CASE("server: parsing a form takes memory in proportion to its size", "[repro][!shouldfail]") {
    std::string body;
    body.reserve(3U << 20U);
    while (body.size() < (3U << 20U)) {
        body += "a=&";
    }
    const std::size_t before = live.load();
    peak = before;
    const auto form = web::parse_params(body);
    const std::size_t used = peak.load() - before;
    CAPTURE(body.size(), used, used / body.size());
    CHECK(used <= 8 * body.size());
}
