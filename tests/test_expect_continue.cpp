// A request with "Expect: 100-continue" is told to go on before the server waits for its body.
#include <array>
#include <catch2/catch_test_macros.hpp>
#include <revet/web.hpp>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

namespace {
// What the client side of fd has been sent, waiting at most a short while for want bytes.
auto read_some(int fd, std::size_t want) -> std::string {
    std::string got;
    std::array<char, 256> buf{};
    timeval tv{.tv_sec = 2, .tv_usec = 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    while (got.size() < want) {
        const ssize_t n = recv(fd, buf.data(), buf.size(), 0);
        if (n <= 0) {
            break;
        }
        got.append(buf.data(), static_cast<std::size_t>(n));
    }
    return got;
}

struct Pair {
    std::array<int, 2> fds{};
    Pair() {
        REQUIRE(socketpair(AF_UNIX, SOCK_STREAM, 0, fds.data()) == 0);
    }
    ~Pair() {
        close(fds[0]);
        close(fds[1]);
    }
    Pair(const Pair&) = delete;
    auto operator=(const Pair&) -> Pair& = delete;
    Pair(Pair&&) = delete;
    auto operator=(Pair&&) -> Pair& = delete;
};

constexpr std::string_view k_continue = "HTTP/1.1 100 Continue\r\n\r\n";
} // namespace

TEST_CASE("a held-back body gets 100 Continue, then is read", "[request]") {
    const Pair p;
    std::string seen;
    std::thread client([&] -> void {
        const std::string_view head = "POST /up HTTP/1.1\r\nHost: x\r\nExpect: 100-Continue\r\nContent-Length: 5\r\n"
                                      "Content-Type: application/x-www-form-urlencoded\r\n\r\n";
        send(p.fds[1], head.data(), head.size(), 0);
        seen = read_some(p.fds[1], k_continue.size());
        send(p.fds[1], "a=bcd", 5, 0);
    });
    const auto req = web::parse_request(p.fds[0]);
    client.join();
    CHECK(seen == k_continue);
    CHECK(req.form.get("a") == "bcd");
}

TEST_CASE("no 100 Continue when the body came with the head or nothing asked for it", "[request]") {
    for (const std::string_view raw :
         {std::string_view("POST /up HTTP/1.1\r\nExpect: 100-continue\r\nContent-Length: 3\r\n\r\na=b"),
          std::string_view("POST /up HTTP/1.1\r\nContent-Length: 3\r\n\r\na=b")}) {
        const Pair p;
        send(p.fds[1], raw.data(), raw.size(), 0);
        const auto req = web::parse_request(p.fds[0]);
        CHECK(req.form.get("a") == "b");
        shutdown(p.fds[0], SHUT_WR);
        CHECK(read_some(p.fds[1], 1).empty());
    }
}
