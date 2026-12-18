// A cached file goes on the wire from the cache itself. What a client receives must be the file, or
// its gzip form, with a Content-Length that matches, on the first read and on every cache hit after.
#include <array>
#include <catch2/catch_test_macros.hpp>
#include <filesystem>
#include <fstream>
#include <revet/web.hpp>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {
struct Tree {
    std::filesystem::path base = std::filesystem::temp_directory_path() / "revet-serve-file-wire-test";
    Tree() {
        std::filesystem::remove_all(base);
        std::filesystem::create_directories(base / "public");
        web::set_public_root(base / "public");
    }
    ~Tree() {
        std::filesystem::remove_all(base);
        web::set_public_root({});
    }
    Tree(const Tree&) = delete;
    auto operator=(const Tree&) -> Tree& = delete;
    Tree(Tree&&) = delete;
    auto operator=(Tree&&) -> Tree& = delete;
};

struct Reply {
    std::string head;
    std::string body;
};

auto serve(const std::vector<web::Route>& routes, const std::string& raw) -> Reply {
    std::array<int, 2> fds{};
    REQUIRE(socketpair(AF_UNIX, SOCK_STREAM, 0, fds.data()) == 0);
    REQUIRE(::send(fds.at(1), raw.data(), raw.size(), 0) == static_cast<ssize_t>(raw.size()));
    shutdown(fds.at(1), SHUT_WR);
    // The server runs beside the reader: a reply larger than the socket buffer would block it otherwise.
    std::thread server([&] -> void { web::on_client(fds.at(0), routes); });
    std::string out;
    std::array<char, 8192> buf{};
    while (true) {
        const ssize_t n = ::recv(fds.at(1), buf.data(), buf.size(), 0);
        if (n <= 0) {
            break;
        }
        out.append(buf.data(), static_cast<std::size_t>(n));
    }
    server.join();
    close(fds.at(1));
    const auto split = out.find("\r\n\r\n");
    REQUIRE(split != std::string::npos);
    return {.head = out.substr(0, split + 2), .body = out.substr(split + 4)};
}

auto header(const std::string& head, const std::string& name) -> std::string {
    const auto at = head.find("\r\n" + name + ": ");
    if (at == std::string::npos) {
        return "";
    }
    const auto from = at + name.size() + 4;
    return head.substr(from, head.find("\r\n", from) - from);
}

auto request(const std::string& method, bool gzip) -> std::string {
    return method + " /app.js HTTP/1.1\r\nHost: t\r\nConnection: close\r\n" +
           (gzip ? "Accept-Encoding: gzip\r\n" : "") + "\r\n";
}
} // namespace

TEST_CASE("serve_file on the wire: a cached file arrives whole, plain and gzipped", "[static][cache]") {
    const Tree t;
    web::detail::FileCache::instance().clear();
    std::string text;
    while (text.size() < 20000) {
        text += "export function f(x) { return x * " + std::to_string(text.size()) + "; }\n";
    }
    std::ofstream(t.base / "public" / "app.js", std::ios::binary) << text;
    std::vector<web::Route> routes;
    routes.push_back(web::Route{.path = "/app.js", .get = [](const web::Request& req) -> web::Response {
                                    return web::serve_file(req, "app.js");
                                }});
    const std::string gzipped = web::detail::gzip_compress(text).value_or("");
    REQUIRE(!gzipped.empty());

    // The first read fills the cache; the rest are hits.
    for (int round = 0; round < 3; ++round) {
        CAPTURE(round);
        const Reply plain = serve(routes, request("GET", false));
        CHECK(plain.body == text);
        CHECK(header(plain.head, "Content-Length") == std::to_string(text.size()));
        CHECK(header(plain.head, "Content-Encoding").empty());

        const Reply gz = serve(routes, request("GET", true));
        CHECK(gz.body == gzipped);
        CHECK(header(gz.head, "Content-Length") == std::to_string(gzipped.size()));
        CHECK(header(gz.head, "Content-Encoding") == "gzip");

        const Reply head = serve(routes, request("HEAD", true));
        CHECK(head.body.empty());
        CHECK(header(head.head, "Content-Length") == std::to_string(text.size()));
    }
}

TEST_CASE("serve_file on the wire: a handler's own body replaces the cached file", "[static][cache]") {
    const Tree t;
    web::detail::FileCache::instance().clear();
    const std::string text(5000, 'a');
    std::ofstream(t.base / "public" / "app.js", std::ios::binary) << text;
    std::vector<web::Route> routes;
    routes.push_back(web::Route{.path = "/app.js", .get = [](const web::Request& req) -> web::Response {
                                    auto r = web::serve_file(req, "app.js");
                                    r.body = "replaced";
                                    return r;
                                }});
    for (int round = 0; round < 2; ++round) {
        const Reply reply = serve(routes, request("GET", true));
        CHECK(reply.body == "replaced");
        CHECK(header(reply.head, "Content-Length") == "8");
    }
}
