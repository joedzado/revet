// The statement cache against a plain model of least-recently-used order, over long random runs:
// whatever is kept, found and dropped must match, at sizes that make the index grow and wrap.
#include <algorithm>
#include <catch2/catch_test_macros.hpp>
#include <cstddef>
#include <cstdint>
#include <list>
#include <revet/db/sqlite.hpp>
#include <string>
#include <vector>

namespace {
using db::sqlite::detail::schema_generation;
using db::sqlite::detail::StmtCache;

// A fixed sequence, so a failure names the same run every time.
struct Rng {
    std::uint64_t state;
    auto next(std::uint64_t below) -> std::uint64_t {
        state = (state * 6364136223846793005ULL) + 1442695040888963407ULL;
        return (state >> 33U) % below;
    }
};

// Texts share long prefixes, so only their last bytes tell them apart.
auto text(std::uint64_t i) -> std::string {
    return "SELECT id, kind, payload FROM items WHERE kind = ? AND id = " + std::to_string(i) + ";";
}

// Least recently used last. Scripts hold no statement, so none is ever mid-run.
struct Model {
    std::size_t capacity;
    std::list<std::string> order;

    auto find(const std::string& sql) -> bool {
        const auto it = std::ranges::find(order, sql);
        if (it == order.end()) {
            return false;
        }
        order.splice(order.begin(), order, it);
        return true;
    }
    void put(const std::string& sql) {
        std::erase(order, sql);
        if (order.size() >= capacity) {
            order.pop_back();
        }
        order.push_front(sql);
    }
};
} // namespace

TEST_CASE("statement cache: random runs keep what a plain LRU keeps", "[sqlite][cache]") {
    for (const std::size_t capacity : {std::size_t{1}, std::size_t{2}, std::size_t{7}, std::size_t{16}, std::size_t{33},
                                       std::size_t{128}, std::size_t{300}}) {
        for (std::uint64_t seed = 1; seed <= 4; ++seed) {
            Rng rng{.state = (seed * 1000) + capacity};
            StmtCache cache(capacity);
            Model model{.capacity = capacity, .order = {}};
            const std::uint64_t texts = (capacity * 2) + 3;
            for (int step = 0; step < 20000; ++step) {
                const std::string sql = text(rng.next(texts));
                CAPTURE(capacity, seed, step, sql);
                const std::uint64_t op = rng.next(10);
                if (op < 6) {
                    const bool hit = cache.find(sql) != nullptr;
                    REQUIRE(hit == model.find(sql));
                    if (!hit) {
                        REQUIRE(cache.put(sql, nullptr, true));
                        model.put(sql);
                    }
                } else if (op < 9) {
                    // A put of a text already held replaces it and makes it the most recent.
                    REQUIRE(cache.put(sql, nullptr, true));
                    model.put(sql);
                } else if (rng.next(50) == 0) {
                    // A schema change drops every idle statement, which is all of them here.
                    schema_generation().fetch_add(1);
                    cache.sync();
                    model.order.clear();
                }
                if (step % 997 == 0) {
                    // Every text agrees, held or not. Looking one up makes it the most recent in both.
                    for (std::uint64_t i = 0; i < texts; ++i) {
                        REQUIRE((cache.find(text(i)) != nullptr) == model.find(text(i)));
                    }
                }
            }
        }
    }
}

TEST_CASE("statement cache: a found entry is the one put under that text", "[sqlite][cache]") {
    StmtCache cache(64);
    for (std::uint64_t i = 0; i < 64; ++i) {
        REQUIRE(cache.put(text(i), nullptr, i % 2 == 0));
    }
    for (std::uint64_t i = 0; i < 64; ++i) {
        const StmtCache::Entry* e = cache.find(text(i));
        REQUIRE(e != nullptr);
        REQUIRE(e->script == (i % 2 == 0));
    }
    // Replacing every entry with the other kind is seen by each lookup.
    for (std::uint64_t i = 0; i < 64; ++i) {
        REQUIRE(cache.put(text(i), nullptr, i % 2 != 0));
    }
    for (std::uint64_t i = 0; i < 64; ++i) {
        REQUIRE(cache.find(text(i))->script == (i % 2 != 0));
    }
    cache.clear();
    REQUIRE(cache.find(text(0)) == nullptr);
    REQUIRE(cache.put(text(0), nullptr, true));
    REQUIRE(cache.find(text(0)) != nullptr);
}
