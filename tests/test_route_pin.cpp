// listen() pins the route table it serves, so a request's lookup skips the check that the table still
// matches its index. Requests to a running server must route as before, and a table used outside
// listen() keeps the check.
#include <arpa/inet.h>
#include <array>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <netinet/in.h>
#include <revet/web.hpp>
#include <string>
#include <sys/socket.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {
int g_port = 0;

auto served_routes() -> const std::vector<web::Route>& {
    static const std::vector<web::Route> routes = [] {
        std::vector<web::Route> r;
        for (int i = 0; i < 300; ++i) {
            r.push_back(web::Route{.path = "/s/" + std::to_string(i), .get = [i](const web::Request&) -> web::Response {
                                       return {.body = "s" + std::to_string(i)};
                                   }});
        }
        r.push_back(web::Route{.path = "/u/:id/p/:post", .get = [](const web::Request& req) -> web::Response {
                                   return {.body = req.params.get("id") + "/" + req.params.get("post")};
                               }});
        return r;
    }();
    return routes;
}

auto fetch(const std::string& path) -> std::string {
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<std::uint16_t>(g_port));
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    // A socket whose connect failed cannot be reused, so each attempt opens a new one.
    int fd = -1;
    bool connected = false;
    for (int attempt = 0; attempt < 500 && !connected; ++attempt) {
        fd = socket(AF_INET, SOCK_STREAM, 0);
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
        connected = connect(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == 0;
        if (!connected) {
            close(fd);
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    REQUIRE(connected);
    const std::string req = "GET " + path + " HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n";
    REQUIRE(send(fd, req.data(), req.size(), 0) == static_cast<ssize_t>(req.size()));
    std::string out;
    std::array<char, 4096> buf{};
    while (true) {
        const ssize_t n = recv(fd, buf.data(), buf.size(), 0);
        if (n <= 0) {
            break;
        }
        out.append(buf.data(), static_cast<std::size_t>(n));
    }
    close(fd);
    const auto body = out.find("\r\n\r\n");
    return body == std::string::npos ? out : out.substr(body + 4);
}
} // namespace

auto free_port() -> int {
    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t len = sizeof(a);
    // NOLINTBEGIN(cppcoreguidelines-pro-type-reinterpret-cast)
    REQUIRE(bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof(a)) == 0);
    REQUIRE(getsockname(fd, reinterpret_cast<sockaddr*>(&a), &len) == 0);
    // NOLINTEND(cppcoreguidelines-pro-type-reinterpret-cast)
    close(fd);
    return ntohs(a.sin_port);
}

TEST_CASE("route pin: a running server routes static and parameterized paths", "[router]") {
    g_port = free_port();
    const pid_t server = fork();
    REQUIRE(server >= 0);
    // The server goes when the test does, whether its checks pass or not.
    struct Reap {
        pid_t pid;
        explicit Reap(pid_t p) : pid(p) {}
        Reap(const Reap&) = delete;
        auto operator=(const Reap&) -> Reap& = delete;
        Reap(Reap&&) = delete;
        auto operator=(Reap&&) -> Reap& = delete;
        ~Reap() {
            if (pid > 0) {
                kill(pid, SIGKILL);
                int st = 0;
                waitpid(pid, &st, 0);
            }
        }
    };
    if (server == 0) {
        auto& cfg = web::detail::server_config();
        cfg.port = g_port;
        cfg.binds = {"127.0.0.1"};
        setenv("REVET_LOG_LEVEL", "error", 1);
        setenv("REVET_COOKIE_KEY", "4f1c9a0e5b7d3c2a8e6f0b1d9c7a5e3f2b4d6c8a0e1f3b5d7c9a2e4f6b8d0c1a", 0);
        try {
            web::listen(served_routes());
        } catch (...) {
        }
        _exit(1);
    }
    const Reap reap{server};
    const auto results = std::vector<std::string>{fetch("/s/0"), fetch("/s/299"), fetch("/u/42/p/7"),
                                                  fetch("/u/a%20b/p/x"), fetch("/missing")};
    REQUIRE(results.at(0) == "s0");
    REQUIRE(results.at(1) == "s299");
    REQUIRE(results.at(2) == "42/7");
    REQUIRE(results.at(3) == "a b/x");
    REQUIRE(results.at(4).find("404") != std::string::npos);
    REQUIRE(web::detail::route_pin().load() == nullptr); // this process never listened
}

TEST_CASE("route pin: another table keeps the check while the server runs", "[router]") {
    std::vector<web::Route> other;
    other.push_back(web::Route{.path = "/a"});
    web::ParamMap params;
    REQUIRE(web::detail::find_route_with(other, "/a", params, web::detail::RouteIndex::Params::borrowed) ==
            &other.at(0));
    other.at(0).path = "/b";
    REQUIRE(web::detail::find_route_with(other, "/a", params, web::detail::RouteIndex::Params::borrowed) == nullptr);
    REQUIRE(web::detail::find_route_with(other, "/b", params, web::detail::RouteIndex::Params::borrowed) ==
            &other.at(0));
}
