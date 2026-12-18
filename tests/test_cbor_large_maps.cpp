// web::cbor finds a repeated key in a large map through a hash table, in a small one by comparing keys.
// Both must refuse the same maps and accept the same maps, at every size and for every kind of key.
#include <catch2/catch_test_macros.hpp>
#include <cstddef>
#include <functional>
#include <revet/cbor.hpp>
#include <string>
#include <vector>

namespace cbor = web::cbor;

namespace {
// The head byte(s) of an item: major type and a count or value below 65536.
auto head(unsigned major, std::size_t n) -> std::string {
    std::string out;
    const auto top = static_cast<unsigned char>(major << 5U);
    if (n < 24) {
        out.push_back(static_cast<char>(top | n));
    } else if (n < 256) {
        out.push_back(static_cast<char>(top | 24U));
        out.push_back(static_cast<char>(n));
    } else {
        out.push_back(static_cast<char>(top | 25U));
        out.push_back(static_cast<char>(n >> 8U));
        out.push_back(static_cast<char>(n & 0xffU));
    }
    return out;
}
auto uint_key(std::size_t i) -> std::string {
    return head(0, i);
}
auto negative_key(std::size_t i) -> std::string {
    return head(1, i); // -1 - i
}
auto text_key(std::size_t i) -> std::string {
    const std::string s = "key-" + std::to_string(i);
    return head(3, s.size()) + s;
}
auto bytes_key(std::size_t i) -> std::string {
    const std::string s = "key-" + std::to_string(i);
    return head(2, s.size()) + s;
}
auto array_key(std::size_t i) -> std::string {
    return head(4, 2) + head(0, i) + head(0, i + 1); // [i, i + 1]
}
// {1: i, 2: 0}, with its two entries in either order: the same key both ways.
auto map_key(std::size_t i, bool swapped) -> std::string {
    const std::string a = head(0, 1) + head(0, i);
    const std::string b = head(0, 2) + head(0, 0);
    return head(5, 2) + (swapped ? b + a : a + b);
}
// A map of the given keys, every value 0.
auto map_of(const std::vector<std::string>& keys) -> std::string {
    std::string out = head(5, keys.size());
    for (const auto& k : keys) {
        out += k + head(0, 0);
    }
    return out;
}
using Maker = std::function<std::string(std::size_t)>;
auto makers() -> std::vector<Maker> {
    return {uint_key,  negative_key, text_key,
            bytes_key, array_key,    [](std::size_t i) -> std::string { return map_key(i, false); }};
}
} // namespace

TEST_CASE("cbor: maps of distinct keys decode at every size up to the cap", "[cbor]") {
    for (const auto& make : makers()) {
        for (const std::size_t n : {std::size_t{1}, std::size_t{15}, std::size_t{16}, std::size_t{17}, std::size_t{64},
                                    std::size_t{255}, std::size_t{256}}) {
            std::vector<std::string> keys;
            for (std::size_t i = 0; i < n; ++i) {
                keys.push_back(make(i));
            }
            const auto v = cbor::decode(map_of(keys));
            REQUIRE(v.has_value());
            REQUIRE(v->as_map()->size() == n);
        }
    }
}

TEST_CASE("cbor: a repeated key is refused wherever the two copies sit", "[cbor]") {
    for (const auto& make : makers()) {
        for (const std::size_t n :
             {std::size_t{2}, std::size_t{16}, std::size_t{17}, std::size_t{100}, std::size_t{256}}) {
            for (const std::size_t first : {std::size_t{0}, n / 2, n - 2}) {
                for (const std::size_t second : {first + 1, n - 1}) {
                    if (second >= n || second == first) {
                        continue;
                    }
                    std::vector<std::string> keys;
                    for (std::size_t i = 0; i < n; ++i) {
                        keys.push_back(make(i));
                    }
                    keys.at(second) = keys.at(first);
                    const auto v = cbor::decode(map_of(keys));
                    REQUIRE_FALSE(v.has_value());
                    REQUIRE(v.error() == cbor::Error::duplicate_key);
                }
            }
        }
    }
}

TEST_CASE("cbor: keys of different kinds with the same content are different keys", "[cbor]") {
    // 40 numbers as unsigned keys, the text of the same numbers, and the same bytes: none repeats another.
    std::vector<std::string> keys;
    for (std::size_t i = 0; i < 40; ++i) {
        keys.push_back(uint_key(i));
        keys.push_back(text_key(i));
        keys.push_back(bytes_key(i));
        keys.push_back(negative_key(i));
    }
    const auto v = cbor::decode(map_of(keys));
    REQUIRE(v.has_value());
    REQUIRE(v->as_map()->size() == 160);
}

TEST_CASE("cbor: a map used as a key repeats whatever order its entries come in", "[cbor]") {
    std::vector<std::string> keys;
    for (std::size_t i = 0; i < 30; ++i) {
        keys.push_back(map_key(i, false));
    }
    keys.push_back(map_key(7, true));
    const auto v = cbor::decode(map_of(keys));
    REQUIRE_FALSE(v.has_value());
    REQUIRE(v.error() == cbor::Error::duplicate_key);

    // An array's order does count: [1, 2] and [2, 1] are two keys.
    keys.assign(30, {});
    for (std::size_t i = 0; i < 30; ++i) {
        keys.at(i) = uint_key(i + 100);
    }
    keys.push_back(head(4, 2) + head(0, 1) + head(0, 2));
    keys.push_back(head(4, 2) + head(0, 2) + head(0, 1));
    REQUIRE(cbor::decode(map_of(keys)).has_value());
}

TEST_CASE("cbor: a repeated key is reported before a later malformed entry", "[cbor]") {
    // 40 entries: the 21st repeats the 1st, and the 30th key is a float, which the decoder does not take.
    std::vector<std::string> keys;
    for (std::size_t i = 0; i < 40; ++i) {
        keys.push_back(uint_key(i));
    }
    keys.at(20) = keys.at(0);
    keys.at(29) = std::string("\xf9\x00\x00", 3);
    const auto v = cbor::decode(map_of(keys));
    REQUIRE_FALSE(v.has_value());
    REQUIRE(v.error() == cbor::Error::duplicate_key);
}
