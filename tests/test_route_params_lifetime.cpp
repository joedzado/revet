// What a reused or copied ParamMap answers after a route lookup, and what a lookup without a mode does.
#include <catch2/catch_test_macros.hpp>
#include <revet/web.hpp>
#include <string>
#include <vector>

namespace {
using Params = web::detail::RouteIndex::Params;

auto routes() -> std::vector<web::Route> {
    std::vector<web::Route> r;
    for (const char* p : {"/one/:a", "/five/:a/:b/:c/:d/:e", "/esc/:a/:b/:c"}) {
        r.push_back(web::Route{.path = p});
    }
    return r;
}
} // namespace

TEST_CASE("route params: a borrowed miss leaves nothing from the lookup before it", "[router]") {
    const auto r = routes();
    const web::detail::RouteIndex index(r);
    web::ParamMap params;
    REQUIRE(index.find(r, "/five/1/2/3/4/5", params, Params::borrowed) == &r.at(1));
    REQUIRE(params.get("e") == "5");
    REQUIRE(index.find(r, "/nowhere/at/all/x/y/z/q", params, Params::borrowed) == nullptr);
    CHECK_FALSE(params.has("a"));
    CHECK_FALSE(params.has("e"));
    REQUIRE(index.find(r, "/esc/x%20/y/z", params, Params::borrowed) == &r.at(2));
    REQUIRE(params.get("a") == "x ");
    REQUIRE(index.find(r, "/missing", params, Params::borrowed) == nullptr);
    CHECK_FALSE(params.has("a"));
    CHECK_FALSE(params.has("c"));
}

TEST_CASE("route params: a lookup without a mode copies them", "[router]") {
    const auto r = routes();
    const web::detail::RouteIndex index(r);
    web::ParamMap params;
    {
        const std::string path = "/one/temporary";
        REQUIRE(index.find(r, path, params) == &r.at(0));
    }
    CHECK(params.data.contains("a"));
    CHECK(params.get("a") == "temporary");
}

TEST_CASE("route params: owned() outlives the request bytes", "[router]") {
    const auto r = routes();
    const web::detail::RouteIndex index(r);
    web::ParamMap kept;
    {
        std::string path = "/five/1/2/3/4/5";
        web::ParamMap params;
        REQUIRE(index.find(r, path, params, Params::borrowed) == &r.at(1));
        kept = params.owned();
        path.assign(path.size(), 'x');
    }
    CHECK(kept.views.empty());
    CHECK(kept.few_count == 0);
    CHECK(kept.get("a") == "1");
    CHECK(kept.get("e") == "5");

    std::string path = "/one/q";
    web::ParamMap two;
    REQUIRE(index.find(r, path, two, Params::borrowed) == &r.at(0));
    const web::ParamMap own = two.owned();
    path.assign(path.size(), 'x');
    CHECK(own.get("a") == "q");
}

TEST_CASE("response: a cached file is never sent with a status that has no body", "[static][cache]") {
    auto file = std::make_shared<web::detail::CachedFile>();
    file->raw = "the file";
    web::Response r;
    r.cached_file = file;
    CHECK(r.payload() == "the file");
    r.status = web::status::not_modified;
    CHECK(r.payload().empty());
    r.status = web::status::no_content;
    CHECK(r.payload().empty());
    r.status = web::status::ok;
    r.body = "edited";
    CHECK(r.payload() == "edited");
}
