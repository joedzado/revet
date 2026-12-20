#pragma once

// A small, strict CBOR (RFC 8949) decoder for the subset WebAuthn uses: integers, byte and text
// strings, arrays, maps, booleans and null, all definite length. Anything else (tags, floats,
// indefinite lengths, duplicate map keys, nesting deeper than max_depth, more than max_items entries
// in one array or map) is an error, never a crash.
//
//   auto v = web::cbor::decode(bytes);                 // whole input must be one item
//   auto [v, used] = web::cbor::decode_prefix(bytes);  // one item, then whatever follows
//   const auto* fmt = v->find("fmt");                  // map lookup by text key
//   const auto* x = key->find(-2);                     // ... or by integer key

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace web::cbor {

enum class Error : std::uint8_t {
    truncated,      // input ended inside an item
    trailing_bytes, // decode(): bytes left over after the item
    unsupported,    // tags, floats, indefinite length, simple values other than false/true/null
    too_deep,       // nested more than max_depth levels
    too_large,      // an integer outside int64, a count larger than the input can hold, or above max_items
    duplicate_key,  // the same key twice in one map
    bad_text,       // text string that is not valid UTF-8
};

struct Bytes {
    std::string data;
};
struct Text {
    std::string data;
};
struct Null {};

struct Value;
struct Entry;

struct Value {
    // Integer, byte string, text string, array, map, bool, null.
    std::variant<std::int64_t, Bytes, Text, std::vector<Value>, std::vector<Entry>, bool, Null> v;

    [[nodiscard]] auto is_int() const -> bool {
        return std::holds_alternative<std::int64_t>(v);
    }
    [[nodiscard]] auto is_bytes() const -> bool {
        return std::holds_alternative<Bytes>(v);
    }
    [[nodiscard]] auto is_text() const -> bool {
        return std::holds_alternative<Text>(v);
    }
    [[nodiscard]] auto is_array() const -> bool {
        return std::holds_alternative<std::vector<Value>>(v);
    }
    [[nodiscard]] auto is_map() const -> bool {
        return std::holds_alternative<std::vector<Entry>>(v);
    }

    [[nodiscard]] auto as_int() const -> const std::int64_t* {
        return std::get_if<std::int64_t>(&v);
    }
    [[nodiscard]] auto as_bytes() const -> const std::string* {
        const auto* b = std::get_if<Bytes>(&v);
        return b != nullptr ? &b->data : nullptr;
    }
    [[nodiscard]] auto as_text() const -> const std::string* {
        const auto* t = std::get_if<Text>(&v);
        return t != nullptr ? &t->data : nullptr;
    }
    [[nodiscard]] auto as_array() const -> const std::vector<Value>* {
        return std::get_if<std::vector<Value>>(&v);
    }
    [[nodiscard]] auto as_map() const -> const std::vector<Entry>* {
        return std::get_if<std::vector<Entry>>(&v);
    }

    // Map lookups: the value under a text or integer key, or nullptr (also when this is not a map).
    [[nodiscard]] inline auto find(std::string_view key) const -> const Value*;
    [[nodiscard]] inline auto find(std::int64_t key) const -> const Value*;
};

struct Entry {
    Value key;
    Value value;
};

inline auto Value::find(std::string_view key) const -> const Value* {
    if (const auto* m = as_map()) {
        for (const auto& e : *m) {
            if (const auto* t = e.key.as_text(); t != nullptr && *t == key) {
                return &e.value;
            }
        }
    }
    return nullptr;
}

inline auto Value::find(std::int64_t key) const -> const Value* {
    if (const auto* m = as_map()) {
        for (const auto& e : *m) {
            if (const auto* i = e.key.as_int(); i != nullptr && *i == key) {
                return &e.value;
            }
        }
    }
    return nullptr;
}

inline constexpr int max_depth = 16;
// WebAuthn's arrays and maps hold a handful of entries. The cap keeps the allocations small whatever an
// attacker sends.
inline constexpr std::uint64_t max_items = 256;

namespace detail {

// Equal for any two keys same_key calls the same: an array's hash follows the order of its items, a
// map's does not follow the order of its entries.
inline auto key_hash(const Value& k) -> std::uint64_t { // NOLINT(misc-no-recursion): depth is capped by max_depth
    const auto mix = [](std::uint64_t h) noexcept -> std::uint64_t {
        h ^= h >> 33U;
        h *= 0xff51afd7ed558ccdULL;
        h ^= h >> 33U;
        return h;
    };
    const std::uint64_t kind = (k.v.index() + 1) * 0x9e3779b97f4a7c15ULL;
    if (const auto* x = k.as_int()) {
        return mix(kind ^ static_cast<std::uint64_t>(*x));
    }
    if (const auto* x = k.as_text()) {
        return mix(kind ^ std::hash<std::string_view>{}(*x));
    }
    if (const auto* x = k.as_bytes()) {
        return mix(kind ^ std::hash<std::string_view>{}(*x));
    }
    if (const auto* x = std::get_if<bool>(&k.v)) {
        return mix(kind ^ static_cast<std::uint64_t>(*x));
    }
    if (const auto* x = k.as_array()) {
        std::uint64_t h = kind;
        for (const auto& item : *x) {
            h = mix(h ^ key_hash(item));
        }
        return h;
    }
    if (const auto* x = k.as_map()) {
        std::uint64_t h = kind;
        for (const auto& e : *x) {
            h += mix(key_hash(e.key) ^ (key_hash(e.value) * 31U));
        }
        return h;
    }
    return mix(kind); // null
}

inline auto same_key_budgeted(const Value& a, const Value& b, int& budget) -> bool {
    if (budget <= 0) {
        return false;
    }
    --budget;
    if (a.v.index() != b.v.index()) {
        return false;
    }
    if (const auto* x = a.as_int()) {
        return *x == *b.as_int();
    }
    if (const auto* x = a.as_text()) {
        return *x == *b.as_text();
    }
    if (const auto* x = a.as_bytes()) {
        return *x == *b.as_bytes();
    }
    if (const auto* x = std::get_if<bool>(&a.v)) {
        return *x == *std::get_if<bool>(&b.v);
    }
    if (std::holds_alternative<Null>(a.v)) {
        return true;
    }
    if (const auto* x = a.as_array()) {
        const auto* y = b.as_array();
        if (x->size() != y->size()) {
            return false;
        }
        for (std::size_t i = 0; i < x->size(); ++i) {
            if (!same_key_budgeted((*x)[i], (*y)[i], budget)) {
                return false;
            }
        }
        return true;
    }
    if (const auto* x = a.as_map()) {
        const auto* y = b.as_map();
        if (x->size() != y->size()) {
            return false;
        }
        for (const auto& ea : *x) {
            bool found = false;
            for (const auto& eb : *y) {
                if (same_key_budgeted(ea.key, eb.key, budget)) {
                    if (!same_key_budgeted(ea.value, eb.value, budget)) {
                        return false;
                    }
                    found = true;
                    break;
                }
                if (budget <= 0) {
                    return false;
                }
            }
            if (!found) {
                return false;
            }
        }
        return true;
    }
    return false;
}

inline auto same_key(const Value& a, const Value& b) -> bool {
    int budget = 4096;
    return same_key_budgeted(a, b, budget);
}

inline auto valid_utf8(std::string_view s) -> bool {
    std::size_t i = 0;
    while (i < s.size()) {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-avoid-unchecked-container-access): index checked above
        const auto c = static_cast<unsigned char>(s[i]);
        std::size_t len = 0;
        std::uint32_t cp = 0;
        if (c < 0x80) {
            ++i;
            continue;
        }
        if (c >= 0xC2 && c <= 0xDF) {
            len = 2;
            cp = c & 0x1FU;
        } else if (c >= 0xE0 && c <= 0xEF) {
            len = 3;
            cp = c & 0x0FU;
        } else if (c >= 0xF0 && c <= 0xF4) {
            len = 4;
            cp = c & 0x07U;
        } else {
            return false;
        }
        if (i + len > s.size()) {
            return false;
        }
        for (std::size_t k = 1; k < len; ++k) {
            // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-avoid-unchecked-container-access): index checked above
            const auto cc = static_cast<unsigned char>(s[i + k]);
            if ((cc & 0xC0U) != 0x80U) {
                return false;
            }
            cp = (cp << 6) | (cc & 0x3FU);
        }
        if ((len == 3 && cp < 0x800) || (len == 4 && (cp < 0x10000 || cp > 0x10FFFF)) ||
            (cp >= 0xD800 && cp <= 0xDFFF)) {
            return false;
        }
        i += len;
    }
    return true;
}

class Reader {
public:
    explicit Reader(std::string_view in) : in_(in) {}

    [[nodiscard]] auto consumed() const -> std::size_t {
        return pos_;
    }

    auto item(int depth) -> std::expected<Value, Error> {
        if (depth > max_depth) {
            return std::unexpected(Error::too_deep);
        }
        if (pos_ >= in_.size()) {
            return std::unexpected(Error::truncated);
        }
        // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-avoid-unchecked-container-access): index checked above
        const auto initial = static_cast<unsigned char>(in_[pos_++]);
        const unsigned major = initial >> 5U;
        const unsigned info = initial & 0x1FU;

        if (major == 7) {
            if (info == 20) {
                return Value{.v = false};
            }
            if (info == 21) {
                return Value{.v = true};
            }
            if (info == 22) {
                return Value{.v = Null{}};
            }
            return std::unexpected(Error::unsupported);
        }
        if (major == 6) {
            return std::unexpected(Error::unsupported); // tags
        }

        auto arg = argument(info);
        if (!arg) {
            return std::unexpected(arg.error());
        }
        const std::uint64_t n = *arg;

        switch (major) {
            case 0:
                if (n > static_cast<std::uint64_t>(INT64_MAX)) {
                    return std::unexpected(Error::too_large);
                }
                return Value{.v = static_cast<std::int64_t>(n)};
            case 1:
                if (n > static_cast<std::uint64_t>(INT64_MAX)) {
                    return std::unexpected(Error::too_large);
                }
                return Value{.v = -1 - static_cast<std::int64_t>(n)};
            case 2:
            case 3: {
                if (n > in_.size() - pos_) {
                    return std::unexpected(Error::truncated);
                }
                const std::string_view slice = in_.substr(pos_, static_cast<std::size_t>(n));
                pos_ += static_cast<std::size_t>(n);
                if (major == 2) {
                    return Value{.v = Bytes{.data = std::string(slice)}};
                }
                if (!valid_utf8(slice)) {
                    return std::unexpected(Error::bad_text);
                }
                return Value{.v = Text{.data = std::string(slice)}};
            }
            case 4: {
                if (n > max_items || n > in_.size() - pos_) {
                    return std::unexpected(Error::too_large); // every item takes a byte
                }
                std::vector<Value> items;
                items.reserve(static_cast<std::size_t>(n));
                for (std::uint64_t i = 0; i < n; ++i) {
                    auto v = item(depth + 1);
                    if (!v) {
                        return std::unexpected(v.error());
                    }
                    items.push_back(std::move(*v));
                }
                return Value{.v = std::move(items)};
            }
            default: { // 5: map
                if (n > max_items || n > (in_.size() - pos_) / 2) {
                    return std::unexpected(Error::too_large); // a pair takes two bytes
                }
                // Up to k_scan_limit keys are compared with each other, which is cheaper than hashing them.
                if (n > k_scan_limit) {
                    return large_map(n, depth);
                }
                std::vector<Entry> entries;
                entries.reserve(static_cast<std::size_t>(n));
                for (std::uint64_t i = 0; i < n; ++i) {
                    auto k = item(depth + 1);
                    if (!k) {
                        return std::unexpected(k.error());
                    }
                    auto v = item(depth + 1);
                    if (!v) {
                        return std::unexpected(v.error());
                    }
                    int key_budget = 4096;
                    for (const auto& e : entries) {
                        if (same_key_budgeted(e.key, *k, key_budget)) {
                            return std::unexpected(Error::duplicate_key);
                        }
                        if (key_budget <= 0) {
                            return std::unexpected(Error::too_large);
                        }
                    }
                    entries.push_back({.key = std::move(*k), .value = std::move(*v)});
                }
                return Value{.v = std::move(entries)};
            }
        }
    }

private:
    static constexpr std::uint64_t k_scan_limit = 16;

    // A map of more than k_scan_limit entries. Each key's slot holds its place in `entries` plus one, so
    // a key meets only the keys that hash as it does and a large map is not quadratic. The table stays
    // under a quarter full. It lives in this function's frame so that small maps never pay for it.
    // NOLINTBEGIN(cppcoreguidelines-pro-bounds-constant-array-index,cppcoreguidelines-pro-bounds-avoid-unchecked-container-access)
    // NOLINTNEXTLINE(misc-no-recursion): depth is capped by max_depth
    [[gnu::noinline]] auto large_map(std::uint64_t n, int depth) -> std::expected<Value, Error> {
        std::array<std::uint16_t, 1024> slots{};
        static_assert(max_items * 4 <= std::tuple_size_v<decltype(slots)>);
        std::vector<Entry> entries;
        entries.reserve(static_cast<std::size_t>(n));
        for (std::uint64_t i = 0; i < n; ++i) {
            auto k = item(depth + 1);
            if (!k) {
                return std::unexpected(k.error());
            }
            auto v = item(depth + 1);
            if (!v) {
                return std::unexpected(v.error());
            }
            for (std::size_t s = key_hash(*k) % slots.size();; s = (s + 1) % slots.size()) {
                if (slots[s] == 0) {
                    slots[s] = static_cast<std::uint16_t>(entries.size() + 1);
                    break;
                }
                if (same_key(entries[slots[s] - 1U].key, *k)) {
                    return std::unexpected(Error::duplicate_key);
                }
            }
            entries.push_back({.key = std::move(*k), .value = std::move(*v)});
        }
        return Value{.v = std::move(entries)};
    }
    // NOLINTEND(cppcoreguidelines-pro-bounds-constant-array-index,cppcoreguidelines-pro-bounds-avoid-unchecked-container-access)

    auto argument(unsigned info) -> std::expected<std::uint64_t, Error> {
        if (info < 24) {
            return info;
        }
        std::size_t width = 0;
        if (info == 24) {
            width = 1;
        } else if (info == 25) {
            width = 2;
        } else if (info == 26) {
            width = 4;
        } else if (info == 27) {
            width = 8;
        } else {
            return std::unexpected(Error::unsupported); // 28-30 reserved, 31 indefinite length
        }
        if (width > in_.size() - pos_) {
            return std::unexpected(Error::truncated);
        }
        std::uint64_t v = 0;
        for (std::size_t i = 0; i < width; ++i) {
            // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-avoid-unchecked-container-access): index checked above
            v = (v << 8U) | static_cast<unsigned char>(in_[pos_++]);
        }
        return v;
    }

    std::string_view in_;
    std::size_t pos_ = 0;
};

} // namespace detail

struct Decoded {
    Value value;
    std::size_t consumed = 0;
};

// One item from the front of `in`; reports how many bytes it used.
[[nodiscard]] inline auto decode_prefix(std::string_view in) -> std::expected<Decoded, Error> {
    detail::Reader r(in);
    auto v = r.item(0);
    if (!v) {
        return std::unexpected(v.error());
    }
    return Decoded{.value = std::move(*v), .consumed = r.consumed()};
}

// The whole input must be exactly one item.
[[nodiscard]] inline auto decode(std::string_view in) -> std::expected<Value, Error> {
    auto d = decode_prefix(in);
    if (!d) {
        return std::unexpected(d.error());
    }
    if (d->consumed != in.size()) {
        return std::unexpected(Error::trailing_bytes);
    }
    return std::move(d->value);
}

} // namespace web::cbor
