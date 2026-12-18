// The server hands a route's parameters to the handler as views into the request it received, not as
// copies. They must read the same as copies did, also from a copy of the Request made in the handler.
#include <array>
#include <catch2/catch_test_macros.hpp>
#include <cstring>
#include <revet/web.hpp>
#include <string>
#include <sys/socket.h>
#include <unistd.h>
#include <vector>

namespace {
// Sends one request through the server's own handling and returns the response body.
auto serve(const std::vector<web::Route>& routes, const std::string& raw) -> std::string {
    std::array<int, 2> fds{};
    REQUIRE(socketpair(AF_UNIX, SOCK_STREAM, 0, fds.data()) == 0);
    REQUIRE(::send(fds.at(1), raw.data(), raw.size(), 0) == static_cast<ssize_t>(raw.size()));
    shutdown(fds.at(1), SHUT_WR);
    web::on_client(fds.at(0), routes);
    std::string out;
    std::array<char, 4096> buf{};
    while (true) {
        const ssize_t n = ::recv(fds.at(1), buf.data(), buf.size(), 0);
        if (n <= 0) {
            break;
        }
        out.append(buf.data(), static_cast<std::size_t>(n));
    }
    close(fds.at(1));
    const auto body = out.find("\r\n\r\n");
    return body == std::string::npos ? out : out.substr(body + 4);
}

auto get(const std::string& path) -> std::string {
    return "GET " + path + " HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n";
}

auto routes() -> std::vector<web::Route> {
    std::vector<web::Route> r;
    r.push_back(web::Route{.path = "/users/:id/posts/:post", .get = [](const web::Request& req) -> web::Response {
                               // A copy outlives nothing here, but must read the same as the original.
                               const web::Request copy = req; // NOLINT(performance-unnecessary-copy-initialization)
                               return {.body = req.params.get("id") + "|" + req.params.get("post") + "|" +
                                               copy.params.get("id") + "|" + copy.params.get("post") + "|" +
                                               req.params.get("missing", "-") + "|" +
                                               std::to_string(req.params.get("post", 0))};
                           }});
    r.push_back(web::Route{.path = "/files/:name", .get = [](const web::Request& req) -> web::Response {
                               return {.body = req.params.get("name") + "|" + (req.params.has("name") ? "y" : "n")};
                           }});
    r.push_back(web::Route{.path = "/static", .get = [](const web::Request& req) -> web::Response {
                               return {.body = "static|" + req.params.get("id", "-")};
                           }});
    // Two parameters with one name: the last one in the path wins, as before.
    r.push_back(web::Route{.path = "/twice/:x/:x", .get = [](const web::Request& req) -> web::Response {
                               return {.body = req.params.get("x")};
                           }});
    return r;
}
} // namespace

TEST_CASE("route params: read from the request as received", "[router]") {
    const auto r = routes();
    REQUIRE(serve(r, get("/users/42/posts/7")) == "42|7|42|7|-|7");
    REQUIRE(serve(r, get("/users/42/posts/7?id=99")) == "42|7|42|7|-|7"); // the query is not a route param
    REQUIRE(serve(r, get("/static")) == "static|-");
    REQUIRE(serve(r, get("/twice/a/b")) == "b");
}

TEST_CASE("route params: an escaped value is decoded, a plain one beside it is not", "[router]") {
    const auto r = routes();
    REQUIRE(serve(r, get("/files/a%20b.txt")) == "a b.txt|y");
    REQUIRE(serve(r, get("/files/plain")) == "plain|y");
    REQUIRE(serve(r, get("/users/a%2Fb/posts/x%41")) == "a/b|xA|a/b|xA|-|0");
}

TEST_CASE("route params: the public lookup still copies into data", "[router]") {
    const auto r = routes();
    web::ParamMap params;
    {
        const std::string path = "/users/5/posts/6";
        REQUIRE(web::find_route(r, path, params) == &r.at(0));
    }
    // The path is gone; copies still read.
    REQUIRE(params.data.size() == 2);
    REQUIRE(params.get("id") == "5");
    REQUIRE(params.get("post") == "6");
}
