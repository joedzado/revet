// find_route narrows a depth's parameterized routes by one segment before it tries them. Whatever it
// narrows by, it must pick the route, and fill the parameters, that trying every route in order would.
#include <algorithm>
#include <catch2/catch_test_macros.hpp>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <revet/sanitize.hpp>
#include <revet/web.hpp>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {
auto split(std::string_view s) -> std::vector<std::string_view> {
    std::vector<std::string_view> out;
    std::size_t pos = 0;
    while (true) {
        const std::size_t slash = s.find('/', pos);
        if (slash == std::string_view::npos) {
            out.push_back(s.substr(pos));
            return out;
        }
        out.push_back(s.substr(pos, slash - pos));
        pos = slash + 1;
    }
}

struct Found {
    std::size_t route = 0;
    std::map<std::string, std::string> params;
    auto operator==(const Found&) const -> bool = default;
};

// The rule the index promises: a path with no parameter wins outright; then, among routes with the
// path's number of segments, the one with the most literal segments, and the earliest of equals.
auto reference(const std::vector<web::Route>& routes, std::string_view path) -> std::optional<Found> {
    for (std::size_t i = 0; i < routes.size(); ++i) {
        if (!routes[i].path.contains(':') && routes[i].path == path) {
            return Found{.route = i, .params = {}};
        }
    }
    const auto segs = split(path);
    std::optional<Found> best;
    std::size_t best_literals = 0;
    for (std::size_t i = 0; i < routes.size(); ++i) {
        if (!routes[i].path.contains(':')) {
            continue;
        }
        const auto pat = split(routes[i].path);
        if (pat.size() != segs.size()) {
            continue;
        }
        Found f{.route = i, .params = {}};
        std::size_t literals = 0;
        bool ok = true;
        for (std::size_t k = 0; k < pat.size() && ok; ++k) {
            if (pat[k].starts_with(':')) {
                f.params[std::string(pat[k].substr(1))] = std::string(segs[k]);
            } else {
                ++literals;
                ok = pat[k] == segs[k];
            }
        }
        if (ok && (!best || literals > best_literals)) {
            best = std::move(f);
            best_literals = literals;
        }
    }
    return best;
}

auto lookup(const std::vector<web::Route>& routes, std::string_view path) -> std::optional<Found> {
    web::ParamMap params;
    params.data.replace({"stale"}, {"left over from the last request"});
    const web::Route* r = web::find_route(routes, path, params);
    if (r == nullptr) {
        return std::nullopt;
    }
    Found f{.route = static_cast<std::size_t>(r - routes.data()), .params = {}};
    for (const auto& [k, v] : params.data) {
        f.params[k] = v;
    }
    return f;
}

auto routes_of(const std::vector<std::string>& paths) -> std::vector<web::Route> {
    std::vector<web::Route> routes;
    routes.reserve(paths.size());
    for (const auto& p : paths) {
        routes.push_back(web::Route{.path = p});
    }
    return routes;
}

// A fixed sequence, so a failure names the same route set every run.
struct Rng {
    std::uint64_t state;
    auto next(std::uint64_t below) -> std::uint64_t {
        state = (state * 6364136223846793005ULL) + 1442695040888963407ULL;
        return (state >> 33U) % below;
    }
};
} // namespace

TEST_CASE("route index: a literal segment beats a parameter wherever the bucket is narrowed", "[router]") {
    // Twelve routes of three segments. The second segment has the most different literals, so the
    // bucket is narrowed by it; the routes with a parameter there must still be tried in their turn.
    const auto routes = routes_of({
        "/api/:kind/:id",
        "/api/users/:id",
        "/api/users/me",
        "/api/notes/:id",
        "/api/notes/new",
        "/api/tags/:id",
        "/api/files/:id",
        "/api/jobs/:id",
        "/api/logs/:id",
        "/:scope/users/:id",
        "/:scope/:kind/latest",
        "/api/:kind/latest",
    });
    for (const std::string_view path :
         {"/api/users/7", "/api/users/me", "/api/notes/new", "/api/notes/9", "/api/other/3", "/api/other/latest",
          "/api/users/latest", "/v2/users/7", "/v2/other/latest", "/v2/other/3", "/api/users", "/api/users/7/edit",
          "/api//7", "/api/users/", "//users/7"}) {
        CAPTURE(path);
        REQUIRE(lookup(routes, path) == reference(routes, path));
    }
    // Named so a reader sees the rule and not only the agreement.
    REQUIRE(lookup(routes, "/api/users/7")->route == 1);
    REQUIRE(lookup(routes, "/api/users/latest")->route == 1); // two literals, declared before "/api/:kind/latest"
    REQUIRE(lookup(routes, "/api/other/latest")->route == 11);
    REQUIRE(lookup(routes, "/v2/users/7")->route == 9);
    REQUIRE_FALSE(lookup(routes, "/v2/other/3").has_value());
}

TEST_CASE("route index: routes that tie on literals keep their declared order", "[router]") {
    // Both match "/a/b/c" with two literals; the one declared first wins, though it has a parameter at
    // the segment the bucket is narrowed by and the other has a literal there.
    std::vector<std::string> paths = {"/a/:x/c", "/a/b/:y"};
    for (int i = 0; i < 12; ++i) {
        paths.push_back("/a/k" + std::to_string(i) + "/:z");
    }
    const auto routes = routes_of(paths);
    REQUIRE(lookup(routes, "/a/b/c") == reference(routes, "/a/b/c"));
    REQUIRE(lookup(routes, "/a/b/c")->route == 0);

    std::swap(paths[0], paths[1]);
    const auto swapped = routes_of(paths);
    REQUIRE(lookup(swapped, "/a/b/c")->route == 0);
    REQUIRE(lookup(swapped, "/a/b/c")->params.at("y") == "c");
}

TEST_CASE("route index: generated route sets agree with trying every route", "[router]") {
    const std::vector<std::string> words = {"a", "b", "c", "users", "notes", "x1", "x2", "x3", "x4", "x5", ""};
    for (std::uint64_t seed = 1; seed <= 60; ++seed) {
        Rng rng{.state = seed};
        const std::size_t count = 1 + rng.next(seed % 3 == 0 ? 6 : 60); // some sets too small to narrow
        std::vector<std::string> paths;
        for (std::size_t i = 0; i < count; ++i) {
            const std::size_t depth = 1 + rng.next(4);
            std::string p;
            for (std::size_t k = 0; k < depth; ++k) {
                p += '/';
                if (rng.next(3) == 0) {
                    p += ":p" + std::to_string(k);
                } else {
                    p += words.at(rng.next(words.size()));
                }
            }
            paths.push_back(std::move(p));
        }
        const auto routes = routes_of(paths);
        for (int probe = 0; probe < 200; ++probe) {
            const std::size_t depth = 1 + rng.next(5);
            std::string path;
            for (std::size_t k = 0; k < depth; ++k) {
                path += '/';
                path += rng.next(8) == 0 ? "zz%2Fq" : words.at(rng.next(words.size()));
            }
            const auto got = lookup(routes, path);
            auto want = reference(routes, path);
            if (want) {
                for (auto& [k, v] : want->params) {
                    v = ::sanitize::url_decode_path(v);
                }
            }
            CAPTURE(seed, path);
            REQUIRE(got == want);
        }
    }
}
