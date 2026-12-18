// find_route keeps an index of the route table and checks on every call that the table is still the one
// it indexed. Any edit to the table between two lookups must be seen by the second.
#include <catch2/catch_test_macros.hpp>
#include <cstddef>
#include <revet/web.hpp>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {
// The position of the route a path resolves to, or -1.
auto at(const std::vector<web::Route>& routes, std::string_view path) -> std::ptrdiff_t {
    web::ParamMap params;
    const web::Route* r = web::find_route(routes, path, params);
    return r == nullptr ? -1 : r - routes.data();
}

auto table(std::size_t n) -> std::vector<web::Route> {
    std::vector<web::Route> routes;
    routes.reserve(n + 8); // room to grow without moving, so the table keeps its address
    for (std::size_t i = 0; i < n; ++i) {
        routes.push_back(web::Route{.path = "/p" + std::to_string(i)});
    }
    return routes;
}
} // namespace

TEST_CASE("route table: a path edited in place is seen, at every length", "[router]") {
    // Lengths on both sides of each step the check takes: under 4 bytes, under 8, up to 16, and past it;
    // 22 bytes is the longest a string keeps inside itself, so longer ones are edited on the heap.
    for (const std::size_t len :
         {1U, 2U, 3U, 4U, 5U, 7U, 8U, 9U, 15U, 16U, 17U, 22U, 23U, 24U, 31U, 32U, 33U, 48U, 49U, 100U}) {
        // Every byte position, so no byte of a path is left out of the check.
        for (std::size_t edit = 1; edit < len; ++edit) {
            auto routes = table(6);
            std::string path = "/" + std::string(len - 1, 'a');
            routes[3].path = path;
            REQUIRE(at(routes, path) == 3);
            routes[3].path[edit] = 'b';
            CAPTURE(len, edit);
            REQUIRE(at(routes, path) == -1);
            path[edit] = 'b';
            REQUIRE(at(routes, path) == 3);
        }
    }
}

TEST_CASE("route table: a path that grows or shrinks is seen", "[router]") {
    auto routes = table(6);
    routes[2].path = "/abc";
    REQUIRE(at(routes, "/abc") == 2);
    routes[2].path.push_back('d');
    REQUIRE(at(routes, "/abc") == -1);
    REQUIRE(at(routes, "/abcd") == 2);
    routes[2].path.resize(2);
    REQUIRE(at(routes, "/abcd") == -1);
    REQUIRE(at(routes, "/a") == 2);
    routes[2].path.clear();
    REQUIRE(at(routes, "/a") == -1);
    REQUIRE(at(routes, "") == 2);
}

TEST_CASE("route table: routes that change places are seen", "[router]") {
    auto routes = table(6);
    REQUIRE(at(routes, "/p1") == 1);
    REQUIRE(at(routes, "/p4") == 4);
    std::swap(routes[1].path, routes[4].path);
    REQUIRE(at(routes, "/p1") == 4);
    REQUIRE(at(routes, "/p4") == 1);

    // Heap-held paths trade their storage when swapped: same bytes in the table, different owners.
    routes[0].path = "/a-path-long-enough-to-live-on-the-heap/0";
    routes[5].path = "/a-path-long-enough-to-live-on-the-heap/5";
    REQUIRE(at(routes, "/a-path-long-enough-to-live-on-the-heap/5") == 5);
    std::swap(routes[0].path, routes[5].path);
    REQUIRE(at(routes, "/a-path-long-enough-to-live-on-the-heap/5") == 0);
    REQUIRE(at(routes, "/a-path-long-enough-to-live-on-the-heap/0") == 5);
}

TEST_CASE("route table: a route added or removed is seen", "[router]") {
    auto routes = table(6);
    REQUIRE(at(routes, "/new") == -1);
    routes.push_back(web::Route{.path = "/new"});
    REQUIRE(at(routes, "/new") == 6);
    routes.push_back(web::Route{.path = "/item/:id"});
    REQUIRE(at(routes, "/item/9") == 7);
    routes.pop_back();
    REQUIRE(at(routes, "/item/9") == -1);
    routes.pop_back();
    REQUIRE(at(routes, "/new") == -1);
    REQUIRE(at(routes, "/p5") == 5);
}

TEST_CASE("route table: a path replaced by one of the same length is seen", "[router]") {
    auto routes = table(6);
    routes[1].path = "/users/:id";
    REQUIRE(at(routes, "/users/7") == 1);
    routes[1].path = "/notes/:id";
    REQUIRE(at(routes, "/users/7") == -1);
    REQUIRE(at(routes, "/notes/7") == 1);
    // The same bytes rewritten leave the table as it was.
    routes[1].path = "/notes/:id";
    REQUIRE(at(routes, "/notes/7") == 1);
}
