#include <algorithm>
#include <catch2/catch_test_macros.hpp>
#include <cstddef>
#include <cstdint>
#include <random>
#include <revet/web.hpp>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {
using Pairs = std::vector<std::pair<std::string_view, std::string_view>>;

// What sort_dedup_views promises: keys in byte order, and for a repeated key the last value given.
auto reference(Pairs v) -> Pairs {
    std::ranges::stable_sort(v, [](const auto& a, const auto& b) -> bool { return a.first < b.first; });
    Pairs out;
    for (std::size_t i = 0; i < v.size(); ++i) {
        if (i + 1 < v.size() && v[i].first == v[i + 1].first) {
            continue;
        }
        out.push_back(v[i]);
    }
    return out;
}
} // namespace

TEST_CASE("sort_dedup_views: empty and single entries are left alone") {
    Pairs none;
    web::sort_dedup_views(none);
    REQUIRE(none.empty());

    Pairs one{{"host", "a"}};
    web::sort_dedup_views(one);
    REQUIRE(one == Pairs{{"host", "a"}});
}

TEST_CASE("sort_dedup_views: keys that share their first 8 bytes") {
    Pairs v{{"sec-fetch-site", "1"}, {"sec-fetch-dest", "2"}, {"sec-fetch", "3"},      {"sec-fetch-mode", "4"},
            {"sec-fetc", "5"},       {"sec-fet", "6"},        {"sec-fetch-dest", "7"}, {"", "8"}};
    const Pairs want = reference(v);
    web::sort_dedup_views(v);
    REQUIRE(v == want);
    REQUIRE(v.front().first.empty());
    REQUIRE(std::ranges::find(v, std::string_view("sec-fetch-dest"), &Pairs::value_type::first)->second == "7");
}

TEST_CASE("sort_dedup_views: a zero byte in a key sorts as a byte, not as the end") {
    using namespace std::string_view_literals;
    Pairs v{{"ab\0c"sv, "1"}, {"ab"sv, "2"}, {"ab\0"sv, "3"}, {"ab\0\0\0\0\0\0\0"sv, "4"}, {"a"sv, "5"}};
    const Pairs want = reference(v);
    web::sort_dedup_views(v);
    REQUIRE(v == want);
}

TEST_CASE("sort_dedup_views: matches a stable sort at every size on both sides of 32") {
    std::mt19937 rng(20261218); // NOLINT(cert-msc32-c,cert-msc51-cpp) fixed seed: the test must repeat
    const std::string alphabet("ab\xff\x01-");
    std::vector<std::string> keys;
    std::vector<std::string> values;
    for (std::size_t n = 0; n <= 40; ++n) {
        for (int round = 0; round < 50; ++round) {
            keys.clear();
            values.clear();
            for (std::size_t i = 0; i < n; ++i) {
                std::string k(rng() % 13, '\0');
                for (char& c : k) {
                    c = alphabet[rng() % alphabet.size()];
                }
                keys.push_back(std::move(k));
                values.push_back(std::to_string(i));
            }
            Pairs v;
            for (std::size_t i = 0; i < n; ++i) {
                v.emplace_back(keys[i], values[i]);
            }
            const Pairs want = reference(v);
            web::sort_dedup_views(v);
            REQUIRE(v == want);
        }
    }
}
