// Static paths are looked up in an open-addressed table: every declared path is found, the first
// route declared with a path keeps it, and a path that was never declared is not found.
#include <catch2/catch_test_macros.hpp>
#include <cstddef>
#include <revet/web.hpp>
#include <string>
#include <vector>

namespace {
auto at(const std::vector<web::Route>& routes, const std::string& path) -> std::ptrdiff_t {
    web::ParamMap params;
    const web::Route* r = web::find_route(routes, path, params);
    return r == nullptr ? -1 : r - routes.data();
}
} // namespace

TEST_CASE("route index: every static path is found among many", "[router]") {
    for (const std::size_t n :
         {std::size_t{0}, std::size_t{1}, std::size_t{2}, std::size_t{7}, std::size_t{64}, std::size_t{1000}}) {
        std::vector<web::Route> routes;
        for (std::size_t i = 0; i < n; ++i) {
            routes.push_back(web::Route{.path = "/s/" + std::to_string(i)});
        }
        routes.push_back(web::Route{.path = "/s/:id"});
        for (std::size_t i = 0; i < n; ++i) {
            CAPTURE(n, i);
            REQUIRE(at(routes, "/s/" + std::to_string(i)) == static_cast<std::ptrdiff_t>(i));
        }
        // Not declared as a static path: the parameterized route takes it.
        REQUIRE(at(routes, "/s/x") == static_cast<std::ptrdiff_t>(n));
        REQUIRE(at(routes, "/missing") == -1);
        REQUIRE(at(routes, "") == -1);
    }
}

TEST_CASE("route index: the first route declared with a static path keeps it", "[router]") {
    std::vector<web::Route> routes;
    for (int i = 0; i < 40; ++i) {
        routes.push_back(web::Route{.path = "/dup/" + std::to_string(i % 10)});
    }
    for (int i = 0; i < 10; ++i) {
        REQUIRE(at(routes, "/dup/" + std::to_string(i)) == i);
    }
}
