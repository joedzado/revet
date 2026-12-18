// Up to two route parameters are held inside the ParamMap itself; more go to its views. A map reused
// for another lookup must answer only for the latest one.
#include <catch2/catch_test_macros.hpp>
#include <optional>
#include <revet/web.hpp>
#include <string>
#include <vector>

namespace {
using Params = web::detail::RouteIndex::Params;

auto routes() -> std::vector<web::Route> {
    std::vector<web::Route> r;
    for (const char* p : {"/one/:a", "/two/:a/:b", "/three/:a/:b/:c", "/four/:a/:b/:c/:d", "/five/:a/:b/:c/:d/:e",
                          "/plain", "/esc/:a/:b/:c/:d"}) {
        r.push_back(web::Route{.path = p});
    }
    return r;
}
} // namespace

TEST_CASE("route params: every count, in place and beyond", "[router]") {
    const auto r = routes();
    const web::detail::RouteIndex index(r);
    const std::vector<std::string> names = {"a", "b", "c", "d", "e"};
    const std::vector<std::string> paths = {"/one/1", "/two/1/2", "/three/1/2/3", "/four/1/2/3/4", "/five/1/2/3/4/5"};
    for (std::size_t n = 1; n <= 5; ++n) {
        web::ParamMap params;
        REQUIRE(index.find(r, paths.at(n - 1), params, Params::borrowed) == &r.at(n - 1));
        for (std::size_t i = 0; i < 5; ++i) {
            CAPTURE(n, i);
            if (i < n) {
                REQUIRE(params.get(names.at(i)) == std::to_string(i + 1));
            } else {
                REQUIRE_FALSE(params.has(names.at(i)));
            }
        }
    }
}

TEST_CASE("route params: a reused map forgets the last lookup", "[router]") {
    const auto r = routes();
    const web::detail::RouteIndex index(r);
    web::ParamMap params;
    REQUIRE(index.find(r, "/three/x/y/z", params, Params::borrowed) == &r.at(2));
    REQUIRE(params.get("c") == "z");
    REQUIRE(index.find(r, "/one/q", params, Params::borrowed) == &r.at(0));
    REQUIRE(params.get("a") == "q");
    REQUIRE_FALSE(params.has("b"));
    REQUIRE_FALSE(params.has("c"));
    REQUIRE(index.find(r, "/five/1/2/3/4/5", params, Params::borrowed) == &r.at(4));
    REQUIRE(params.get("e") == "5");
    REQUIRE(index.find(r, "/plain", params, Params::borrowed) == &r.at(5));
    REQUIRE_FALSE(params.has("a"));
    REQUIRE_FALSE(params.has("e"));
    REQUIRE(index.find(r, "/two/1/2", params, Params::borrowed) == &r.at(1));
    REQUIRE(index.find(r, "/nowhere/at/all/x/y/z/q", params, Params::borrowed) == nullptr);
    // A copy keeps reading what the original read.
    REQUIRE(index.find(r, "/three/x/y/z", params, Params::borrowed) == &r.at(2));
    const web::ParamMap copy = params; // NOLINT(performance-unnecessary-copy-initialization)
    REQUIRE(copy.get("a") == "x");
    REQUIRE(copy.get("c") == "z");
}

TEST_CASE("route params: escaped values beside in-place and spilled ones", "[router]") {
    const auto r = routes();
    const web::detail::RouteIndex index(r);
    web::ParamMap params;
    REQUIRE(index.find(r, "/esc/a%20/b/c%2F/d", params, Params::borrowed) == &r.at(6));
    REQUIRE(params.get("a") == "a ");
    REQUIRE(params.get("b") == "b");
    REQUIRE(params.get("c") == "c/");
    REQUIRE(params.get("d") == "d");
    REQUIRE(index.find(r, "/two/%41/b", params, Params::borrowed) == &r.at(1));
    REQUIRE(params.get("a") == "A");
    REQUIRE(params.get("b") == "b");
    REQUIRE_FALSE(params.has("c"));
    // operator[] copies a borrowed value into data, then reads it from there.
    REQUIRE(params["b"] == "b");
    REQUIRE(params.data.contains("b"));
}
