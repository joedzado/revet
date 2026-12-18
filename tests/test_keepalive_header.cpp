// Regression: keep-alive responses advertised "timeout=5, max=100" while the reactor kept idle
// connections 15 s and served 1000 requests each, so clients closed sockets early.
#include <catch2/catch_test_macros.hpp>
#include <revet/web.hpp>

#include <array>
#include <charconv>
#include <string>
#include <sys/socket.h>
#include <unistd.h>

namespace {
auto header_int(std::string_view head, std::string_view key) -> int {
    const auto at = head.find(key);
    REQUIRE(at != std::string_view::npos);
    int v = 0;
    const auto* first = head.data() + at + key.size();
    (void)std::from_chars(first, head.data() + head.size(), v);
    return v;
}
} // namespace

TEST_CASE("Keep-Alive header matches the limits the reactor enforces", "[http][keepalive]") {
    std::array<int, 2> sv{};
    REQUIRE(::socketpair(AF_UNIX, SOCK_STREAM, 0, sv.data()) == 0);
    web::Response r;
    r.body = "ok";
    web::send_response(sv[0], r, false, true);
    ::close(sv[0]);
    std::string got;
    std::array<char, 1024> buf{};
    for (ssize_t n = 0; (n = ::read(sv[1], buf.data(), buf.size())) > 0;) {
        got.append(buf.data(), static_cast<size_t>(n));
    }
    ::close(sv[1]);
    CHECK(got.contains("Connection: keep-alive"));
    CHECK(header_int(got, "Keep-Alive: timeout=") == web::detail::KeepAliveReactor::kIdleTimeoutSec);
    CHECK(header_int(got, ", max=") == web::detail::KeepAliveReactor::kMaxKeepAliveReqs);
}
