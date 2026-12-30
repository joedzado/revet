#pragma once

#include "sanitize.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <concepts>
#include <cstdio>
#include <initializer_list>
#include <ranges>
#include <string>
#include <utility>
#include <vector>

namespace html {

// ── compile-time string for NTTP ─────────────────────────────────────────────
template<size_t N>
struct fixed_string {
    std::array<char, N> value{};
    // A string literal binds only to a C array reference.
    // NOLINTBEGIN(*-explicit-constructor): implicit on purpose, the html DSL builds nodes and attributes from plain
    // values
    consteval fixed_string(const char (&s)[N]) { // NOLINT(*-avoid-c-arrays)
        std::ranges::copy(s, value.begin());
    }
};
template<size_t N>
fixed_string(const char (&)[N]) -> fixed_string<N>; // NOLINT(*-avoid-c-arrays)

// ── base node ─────────────────────────────────────────────────────────────────
struct raw_tag {};

struct Node {
    // A child starting with a space is read as an attribute by detail::split, so text
    // must never start with one, or " onclick=x" in user data would become a live attribute.
    static constexpr auto escape_text(std::string_view s) -> std::string {
        if (!s.starts_with(' ')) {
            return sanitize::html_escape(s);
        }
        std::string out;
        out.reserve(s.size() + 5);
        out.append("&#32;");
        sanitize::append_html_escaped(out, s.substr(1));
        return out;
    }

    std::string str;

    constexpr Node() = default;
    constexpr Node(const std::string& s) : str(escape_text(s)) {}
    constexpr Node(std::string_view s) : str(escape_text(s)) {}
    // String literals (const char[N]) may use the " #id" and " .class" shorthand.
    // Runtime pointers (const char*, char*) and mutable char buffers NEVER can.
    static constexpr auto bounded_len(const char* s, size_t n) noexcept -> size_t {
        size_t i = 0;
        while (i < n && s[i] != '\0') { // NOLINT(cppcoreguidelines-pro-bounds-pointer-arithmetic)
            ++i;
        }
        return i;
    }

    template<size_t N>
    constexpr Node(const char (&s)[N]) // NOLINT(*-avoid-c-arrays)
        : str(escape_literal(std::string_view(s, bounded_len(s, N)))) {}
    template<size_t N>
    constexpr Node(char (&s)[N]) // NOLINT(*-avoid-c-arrays)
        : str(escape_text(std::string_view(s, bounded_len(s, N)))) {}
    template<typename P>
        requires std::same_as<std::remove_cvref_t<P>, const char*> || std::same_as<std::remove_cvref_t<P>, char*>
    constexpr Node(P&& s) : str(s != nullptr ? escape_text(std::string_view(s)) : std::string{}) {}
    constexpr Node(std::nullptr_t) noexcept {}

    static constexpr auto escape_literal(std::string_view sv) -> std::string {
        if (sv.starts_with(" #") || sv.starts_with(" .")) {
            return sanitize::html_escape(sv);
        }
        return escape_text(sv);
    }
    static constexpr auto escape_cstr(const char* s) -> std::string {
        if (s == nullptr) {
            return {};
        }
        return escape_text(std::string_view(s));
    }
    constexpr Node(raw_tag /*unused*/, std::string s) : str(std::move(s)) {}

    template<std::integral T>
        requires(!std::is_same_v<T, bool>) && (!std::is_same_v<T, char>) && (!std::is_same_v<T, signed char>) &&
                (!std::is_same_v<T, unsigned char>)
    Node(T v) {
        std::array<char, 32> buf{};
        const auto [ptr, ec] = std::to_chars(buf.data(), buf.data() + buf.size(), v);
        if (ec == std::errc{}) {
            str.assign(buf.data(), static_cast<size_t>(ptr - buf.data()));
        }
    }

    template<std::floating_point T>
    Node(T v) {
        std::array<char, 64> buf{};
        const auto [ptr, ec] = std::to_chars(buf.begin(), buf.end(), v);
        if (ec == std::errc{}) {
            str.assign(buf.data(), static_cast<size_t>(ptr - buf.data()));
        } else {
            char tmp[64];
            const int n = std::snprintf(tmp, sizeof(tmp), "%g", static_cast<double>(v));
            if (n > 0) {
                str.assign(tmp, static_cast<size_t>(n));
            }
        }
    }

    constexpr operator std::string() const& {
        return str;
    }
    constexpr operator std::string() && {
        return std::move(str);
    }
};

constexpr auto operator+=(Node& lhs, const Node& rhs) -> Node& {
    lhs.str.append(rhs.str);
    return lhs;
}

constexpr auto operator+(Node lhs, const Node& rhs) -> Node {
    lhs.str.append(rhs.str);
    return lhs;
}

// ── Numbers ──────────────────────────────────────────────────────────────────
// Appends shortest text for a number, rounded to `decimals` places: 12.5, 3, -0.25. Never "1e+06".
inline void append_num(std::string& out, double v, int decimals = 3) {
    if (!std::isfinite(v)) {
        out.push_back('0');
        return;
    }
    const int prec = std::clamp(decimals, 0, 20);
    std::array<char, 128> buf{};
    const auto [ptr, ec] = std::to_chars(buf.data(), buf.data() + buf.size(), v, std::chars_format::fixed, prec);
    if (ec != std::errc{}) {
        char tmp[512];
        const int n = std::snprintf(tmp, sizeof(tmp), "%.*f", prec, v);
        std::string s = n > 0 ? std::string(tmp, static_cast<std::size_t>(n)) : std::string{};
        if (s.contains('.')) {
            s.erase(s.find_last_not_of('0') + 1);
            if (s.back() == '.') {
                s.pop_back();
            }
        }
        if (s == "-0") {
            s = "0";
        }
        out.append(s);
        return;
    }
    std::string_view sv(buf.data(), static_cast<std::size_t>(ptr - buf.data()));
    if (prec > 0 && sv.contains('.')) {
        while (!sv.empty() && sv.back() == '0') {
            sv.remove_suffix(1);
        }
        if (!sv.empty() && sv.back() == '.') {
            sv.remove_suffix(1);
        }
    }
    if (sv == "-0") {
        sv = "0";
    }
    out.append(sv);
}

inline auto num(double v, int decimals = 3) -> std::string {
    std::string s;
    append_num(s, v, decimals);
    return s;
}

// An attribute value: text, or a number (integers as-is, floats via num()).
// Borrows string_view when constructed from literals or strings (zero heap allocation).
struct attr_value {
    std::string owned;
    std::string_view s;
    constexpr attr_value(std::string_view v) : s(v) {}
    constexpr attr_value(const char* v) : s(v == nullptr ? std::string_view{} : std::string_view(v)) {}
    constexpr attr_value(const std::string& v) : s(v) {}
    constexpr attr_value(std::string&& v) : owned(std::move(v)), s(owned) {}
    constexpr attr_value(const attr_value& o) : owned(o.owned), s(owned.empty() ? o.s : std::string_view(owned)) {}
    constexpr attr_value(attr_value&& o) noexcept
        : owned(std::move(o.owned)), s(owned.empty() ? o.s : std::string_view(owned)) {}
    constexpr auto operator=(const attr_value& o) -> attr_value& {
        if (this != &o) {
            owned = o.owned;
            s = owned.empty() ? o.s : std::string_view(owned);
        }
        return *this;
    }
    constexpr auto operator=(attr_value&& o) noexcept -> attr_value& {
        if (this != &o) {
            owned = std::move(o.owned);
            s = owned.empty() ? o.s : std::string_view(owned);
        }
        return *this;
    }
    constexpr ~attr_value() = default;
    // Anything else that converts to text, such as an i18n::Str.
    template<typename T>
        requires std::convertible_to<const T&, std::string_view> && (!std::convertible_to<const T&, const char*>) &&
                 (!std::same_as<T, std::string>) && (!std::same_as<T, std::string_view>)
    constexpr attr_value(const T& v) : s(std::string_view(v)) {}
    template<std::integral T>
        requires(!std::is_same_v<T, bool>) && (!std::is_same_v<T, char>)
    attr_value(T v) {
        std::array<char, 32> buf{};
        const auto [ptr, ec] = std::to_chars(buf.data(), buf.data() + buf.size(), v);
        if (ec == std::errc{}) {
            owned.assign(buf.data(), static_cast<size_t>(ptr - buf.data()));
        }
        s = owned;
    }
    template<std::floating_point T>
    attr_value(T v) : owned(num(static_cast<double>(v))), s(owned) {}
    // NOLINTEND(*-explicit-constructor)
};

// ── Helpers ──────────────────────────────────────────────────────────────────
constexpr auto raw(std::string s) -> Node {
    return Node{raw_tag{}, std::move(s)};
}

template<typename... Args>
auto fragment(Args&&... args) -> Node {
    if constexpr (sizeof...(Args) == 0) {
        return {};
    } else {
        // NOLINTBEGIN(cppcoreguidelines-pro-bounds-pointer-arithmetic)
        std::array<Node, sizeof...(Args)> nodes{Node(std::forward<Args>(args))...};
        size_t total = 0;
        for (const auto& n : nodes) {
            total += n.str.size();
        }
        std::string result;
        result.resize_and_overwrite(total, [&](char* buf, size_t /*cap*/) noexcept -> size_t {
            char* p = buf;
            for (const auto& n : nodes) {
                if (!n.str.empty()) {
                    std::memcpy(p, n.str.data(), n.str.size());
                    p += n.str.size();
                }
            }
            return total;
        });
        return Node{raw_tag{}, std::move(result)};
        // NOLINTEND(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    }
}

namespace detail {
// The strict-CSP nonce for the request being rendered on this thread; empty when strict CSP is off.
// web::security::middleware fills it; page rendering stamps it on the scripts it adds.
inline auto csp_nonce() -> std::string& {
    thread_local std::string nonce;
    return nonce;
}

// NOLINTBEGIN(cppcoreguidelines-pro-bounds-pointer-arithmetic,cppcoreguidelines-pro-bounds-avoid-unchecked-container-access,cppcoreguidelines-pro-bounds-constant-array-index)
constexpr std::array<std::uint8_t, 256> kValidAttrChar = [] constexpr -> std::array<std::uint8_t, 256> {
    std::array<std::uint8_t, 256> t{};
    for (unsigned c = 'a'; c <= 'z'; ++c) {
        t[c] = 1;
    }
    for (unsigned c = 'A'; c <= 'Z'; ++c) {
        t[c] = 1;
    }
    for (unsigned c = '0'; c <= '9'; ++c) {
        t[c] = 1;
    }
    t[static_cast<unsigned>('-')] = 1;
    t[static_cast<unsigned>('_')] = 1;
    t[static_cast<unsigned>(':')] = 1;
    t[static_cast<unsigned>('.')] = 1;
    return t;
}();

constexpr auto is_valid_attr_char(char c) noexcept -> bool {
    return kValidAttrChar[static_cast<unsigned char>(c)] != 0;
}

constexpr auto is_valid_attr_name(std::string_view name) noexcept -> bool {
    return !name.empty() && std::ranges::all_of(name, is_valid_attr_char);
}

constexpr auto ascii_lower(char c) noexcept -> char {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(static_cast<unsigned char>(c) | 0x20U) : c;
}

// Neutralizes </tag_name (case-insensitive) inside raw-text elements (<script>, <style>) so content cannot break out.
constexpr void append_escaped_closing_tag(std::string& out, std::string_view content, std::string_view tag_name) {
    const size_t needle_len = 2 + tag_name.size();
    size_t pos = 0;
    while (pos < content.size()) {
        const size_t hit = content.find("</", pos);
        if (hit == std::string_view::npos || hit + needle_len > content.size()) {
            out.append(content.data() + pos, content.size() - pos);
            return;
        }
        bool match = true;
        for (size_t j = 0; j < tag_name.size(); ++j) {
            if (ascii_lower(content[hit + 2 + j]) != ascii_lower(tag_name[j])) {
                match = false;
                break;
            }
        }
        if (match) {
            out.append(content.data() + pos, hit - pos);
            out.append("<\\/", 3);
            pos = hit + 2;
        } else {
            out.append(content.data() + pos, (hit + 2) - pos);
            pos = hit + 2;
        }
    }
}

constexpr auto escape_closing_tag(std::string_view content, std::string_view tag_name) -> std::string {
    if (!content.contains("</")) {
        return std::string(content);
    }
    std::string out;
    out.reserve(content.size() + 4);
    append_escaped_closing_tag(out, content, tag_name);
    return out;
}
// NOLINTEND(cppcoreguidelines-pro-bounds-pointer-arithmetic,cppcoreguidelines-pro-bounds-avoid-unchecked-container-access,cppcoreguidelines-pro-bounds-constant-array-index)
} // namespace detail

struct attr_t {
    // NOLINTBEGIN(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    [[nodiscard]] constexpr auto unchecked(std::string_view name, std::string_view val) const -> Node {
        if !consteval {
            if (sanitize::detail::find_first_html_special_simd(val, 0) == std::string_view::npos) {
                std::string out;
                const size_t total = 1 + name.size() + 2 + val.size() + 1;
                out.resize_and_overwrite(total, [&](char* buf, size_t /*cap*/) noexcept -> size_t {
                    char* p = buf;
                    *p++ = ' ';
                    std::memcpy(p, name.data(), name.size());
                    p += name.size();
                    *p++ = '=';
                    *p++ = '"';
                    if (!val.empty()) {
                        std::memcpy(p, val.data(), val.size());
                        p += val.size();
                    }
                    *p++ = '"';
                    return total;
                });
                return Node{raw_tag{}, std::move(out)};
            }
        }
        std::string out;
        out.reserve(name.size() + val.size() + 4);
        out.push_back(' ');
        out.append(name);
        out.append("=\"");
        sanitize::append_html_escaped(out, val);
        out.push_back('"');
        return Node{raw_tag{}, std::move(out)};
    }

    template<std::integral T>
        requires(!std::is_same_v<T, bool>) && (!std::is_same_v<T, char>) && (!std::is_same_v<T, signed char>) &&
                (!std::is_same_v<T, unsigned char>)
    [[nodiscard]] auto unchecked_int(std::string_view name, T val) const -> Node {
        std::string out;
        out.resize_and_overwrite(name.size() + 28, [&](char* buf, size_t /*cap*/) noexcept -> size_t {
            char* p = buf;
            *p++ = ' ';
            std::memcpy(p, name.data(), name.size());
            p += name.size();
            *p++ = '=';
            *p++ = '"';
            const auto [ptr, ec] = std::to_chars(p, p + 24, val);
            if (ec == std::errc{}) {
                p = ptr;
            }
            *p++ = '"';
            return static_cast<size_t>(p - buf);
        });
        return Node{raw_tag{}, std::move(out)};
    }
    // NOLINTEND(cppcoreguidelines-pro-bounds-pointer-arithmetic)

    constexpr auto operator()(std::string_view name, const attr_value& value) const -> Node {
        if (!detail::is_valid_attr_name(name)) {
            return {};
        }
        return unchecked(name, value.s);
    }

    // Common Attributes
    [[nodiscard]] constexpr auto id(const attr_value& v) const {
        return unchecked("id", v.s);
    }
    [[nodiscard]] constexpr auto name(const attr_value& v) const {
        return unchecked("name", v.s);
    }
    [[nodiscard]] constexpr auto type(const attr_value& v) const {
        return unchecked("type", v.s);
    }
    [[nodiscard]] constexpr auto value(const attr_value& v) const {
        return unchecked("value", v.s);
    }
    [[nodiscard]] constexpr auto placeholder(const attr_value& v) const {
        return unchecked("placeholder", v.s);
    }
    [[nodiscard]] auto href(const attr_value& v) const {
        return unchecked("href", sanitize::safe_url_view(v.s));
    }
    [[nodiscard]] auto src(const attr_value& v) const {
        return unchecked("src", sanitize::safe_url_view(v.s));
    }
    [[nodiscard]] constexpr auto for_(const attr_value& v) const {
        return unchecked("for", v.s);
    }
    [[nodiscard]] constexpr auto style(const attr_value& v) const {
        return unchecked("style", v.s);
    }
    [[nodiscard]] constexpr auto title(const attr_value& v) const {
        return unchecked("title", v.s);
    }
    [[nodiscard]] constexpr auto width(const attr_value& v) const {
        return unchecked("width", v.s);
    }
    [[nodiscard]] constexpr auto height(const attr_value& v) const {
        return unchecked("height", v.s);
    }
    [[nodiscard]] constexpr auto alt(const attr_value& v) const {
        return unchecked("alt", v.s);
    }
    [[nodiscard]] constexpr auto loading(const attr_value& v) const {
        return unchecked("loading", v.s);
    }
    [[nodiscard]] constexpr auto rel(const attr_value& v) const {
        return unchecked("rel", v.s);
    }
    [[nodiscard]] constexpr auto target(const attr_value& v) const {
        return unchecked("target", v.s);
    }
    [[nodiscard]] constexpr auto charset(const attr_value& v) const {
        return unchecked("charset", v.s);
    }
    [[nodiscard]] constexpr auto content(const attr_value& v) const {
        return unchecked("content", v.s);
    }
    [[nodiscard]] constexpr auto method(const attr_value& v) const {
        return unchecked("method", v.s);
    }
    [[nodiscard]] auto action(const attr_value& v) const {
        return unchecked("action", sanitize::safe_url_view(v.s));
    }
    [[nodiscard]] constexpr auto autocomplete(const attr_value& v) const {
        return unchecked("autocomplete", v.s);
    }
    [[nodiscard]] constexpr auto enctype(const attr_value& v) const {
        return unchecked("enctype", v.s);
    }
    [[nodiscard]] constexpr auto accept(const attr_value& v) const {
        return unchecked("accept", v.s);
    }
    [[nodiscard]] constexpr auto min(const attr_value& v) const {
        return unchecked("min", v.s);
    }
    [[nodiscard]] constexpr auto max(const attr_value& v) const {
        return unchecked("max", v.s);
    }
    [[nodiscard]] constexpr auto maxlength(const attr_value& v) const {
        return unchecked("maxlength", v.s);
    }
    [[nodiscard]] constexpr auto step(const attr_value& v) const {
        return unchecked("step", v.s);
    }
    [[nodiscard]] constexpr auto class_(const attr_value& v) const {
        return unchecked("class", v.s);
    }
    [[nodiscard]] auto data(std::string_view key, const attr_value& value) const -> Node {
        if (!detail::is_valid_attr_name(key)) {
            return {};
        }
        std::string full;
        full.reserve(5 + key.size());
        full.append("data-", 5);
        full.append(key);
        return (*this)(full, value);
    }

    // Fixed-value attributes — pre-fill common single-value attrs so callers never pass them as strings.
    [[nodiscard]] constexpr auto post() const {
        return Node{raw_tag{}, " method=\"POST\""};
    }
    [[nodiscard]] constexpr auto multipart() const {
        return Node{raw_tag{}, " enctype=\"multipart/form-data\""};
    }
    [[nodiscard]] constexpr auto accept_images() const {
        return Node{raw_tag{}, " accept=\"image/*\""};
    }
    [[nodiscard]] constexpr auto accept_videos() const {
        return Node{raw_tag{}, " accept=\"video/*\""};
    }
    [[nodiscard]] constexpr auto accept_audio() const {
        return Node{raw_tag{}, " accept=\"audio/*\""};
    }
    [[nodiscard]] constexpr auto accept_pdf() const {
        return Node{raw_tag{}, " accept=\".pdf\""};
    }

    // Boolean Attributes
    [[nodiscard]] constexpr auto required() const {
        return Node{raw_tag{}, " required"};
    }
    [[nodiscard]] constexpr auto disabled() const {
        return Node{raw_tag{}, " disabled"};
    }
    [[nodiscard]] constexpr auto readonly() const {
        return Node{raw_tag{}, " readonly"};
    }
    [[nodiscard]] constexpr auto checked() const {
        return Node{raw_tag{}, " checked"};
    }
    [[nodiscard]] constexpr auto selected() const {
        return Node{raw_tag{}, " selected"};
    }
    [[nodiscard]] constexpr auto multiple() const {
        return Node{raw_tag{}, " multiple"};
    }
    [[nodiscard]] constexpr auto autofocus() const {
        return Node{raw_tag{}, " autofocus"};
    }
    [[nodiscard]] constexpr auto hidden() const {
        return Node{raw_tag{}, " hidden"};
    }
    [[nodiscard]] constexpr auto novalidate() const {
        return Node{raw_tag{}, " novalidate"};
    }

    // Events
    [[nodiscard]] constexpr auto onclick(const attr_value& v) const {
        return (*this)("onclick", v);
    }
    [[nodiscard]] constexpr auto oninput(const attr_value& v) const {
        return (*this)("oninput", v);
    }
    [[nodiscard]] constexpr auto onchange(const attr_value& v) const {
        return (*this)("onchange", v);
    }
    [[nodiscard]] constexpr auto onsubmit(const attr_value& v) const {
        return (*this)("onsubmit", v);
    }
    // Accessibility and data
    [[nodiscard]] constexpr auto role(const attr_value& v) const {
        return (*this)("role", v);
    }
    [[nodiscard]] constexpr auto aria_label(const attr_value& v) const {
        return (*this)("aria-label", v);
    }
    // aria("pressed", "true") -> aria-pressed="true"
    [[nodiscard]] auto aria(std::string_view name, const attr_value& v) const -> Node {
        if (!detail::is_valid_attr_name(name)) {
            return {};
        }
        std::string full;
        full.reserve(5 + name.size());
        full.append("aria-", 5);
        full.append(name);
        return (*this)(full, v);
    }
    [[nodiscard]] constexpr auto inputmode(const attr_value& v) const {
        return (*this)("inputmode", v);
    }
    [[nodiscard]] constexpr auto rows(const attr_value& v) const {
        return (*this)("rows", v);
    }
    [[nodiscard]] constexpr auto cols(const attr_value& v) const {
        return (*this)("cols", v);
    }
    [[nodiscard]] constexpr auto download(const attr_value& v = "") const {
        return (*this)("download", v);
    }
    [[nodiscard]] constexpr auto tabindex(const attr_value& v) const {
        return (*this)("tabindex", v);
    }
    [[nodiscard]] constexpr auto lang(const attr_value& v) const {
        return (*this)("lang", v);
    }
    [[nodiscard]] constexpr auto defer() const {
        return Node{raw_tag{}, " defer"};
    }
    [[nodiscard]] constexpr auto async() const {
        return Node{raw_tag{}, " async"};
    }
    [[nodiscard]] constexpr auto inert() const {
        return Node{raw_tag{}, " inert"};
    }
    [[nodiscard]] constexpr auto open() const {
        return Node{raw_tag{}, " open"};
    }
    // Popover API & Invoker Commands (Baseline Newly Available)
    [[nodiscard]] constexpr auto popover(const attr_value& v = "auto") const {
        return (*this)("popover", v);
    }
    [[nodiscard]] constexpr auto popovertarget(const attr_value& v) const {
        return (*this)("popovertarget", v);
    }
    [[nodiscard]] constexpr auto popovertargetaction(const attr_value& v) const {
        return (*this)("popovertargetaction", v);
    }
    [[nodiscard]] constexpr auto commandfor(const attr_value& v) const {
        return (*this)("commandfor", v);
    }
    [[nodiscard]] constexpr auto command(const attr_value& v) const {
        return (*this)("command", v);
    }
    [[nodiscard]] constexpr auto closedby(const attr_value& v) const {
        return (*this)("closedby", v);
    }
    // Resource loading, images & CSP
    [[nodiscard]] constexpr auto fetchpriority(const attr_value& v) const {
        return (*this)("fetchpriority", v);
    }
    [[nodiscard]] constexpr auto decoding(const attr_value& v) const {
        return (*this)("decoding", v);
    }
    [[nodiscard]] constexpr auto srcset(const attr_value& v) const {
        return (*this)("srcset", v);
    }
    [[nodiscard]] constexpr auto sizes(const attr_value& v) const {
        return (*this)("sizes", v);
    }
    [[nodiscard]] constexpr auto crossorigin(const attr_value& v = "anonymous") const {
        return (*this)("crossorigin", v);
    }
    [[nodiscard]] constexpr auto integrity(const attr_value& v) const {
        return (*this)("integrity", v);
    }
    [[nodiscard]] constexpr auto nonce(const attr_value& v) const {
        return (*this)("nonce", v);
    }
    [[nodiscard]] constexpr auto enterkeyhint(const attr_value& v) const {
        return (*this)("enterkeyhint", v);
    }
    [[nodiscard]] constexpr auto spellcheck(const attr_value& v) const {
        return (*this)("spellcheck", v);
    }
    [[nodiscard]] constexpr auto list(const attr_value& v) const {
        return (*this)("list", v);
    }
};

inline constexpr attr_t attr;

// Type-safe element ID. Place directly in element children to set id="name",
// or call .for_() to produce a matching for="name" attribute.
//   static constexpr html::id MY_ID{"foo"};
//   html::div{MY_ID, ...}           → <div id="foo">
//   html::label{MY_ID.for_(), ...}  → <label for="foo">
namespace detail {
constexpr auto make_id_node(std::string_view name) -> Node {
    std::string out;
    out.reserve(name.size() + 2);
    out.append(" #");
    sanitize::append_html_escaped(out, name);
    return Node{raw_tag{}, std::move(out)};
}
inline auto make_id_selector(std::string_view name) -> std::string {
    std::string out;
    out.reserve(name.size() + 1);
    out.push_back('#');
    out.append(name);
    return out;
}
} // namespace detail

struct id {
    std::string_view name;
    constexpr explicit id(std::string_view n) : name(n) {}
    // NOLINTBEGIN(*-explicit-constructor): implicit on purpose, the html DSL builds nodes and attributes from plain
    // values
    constexpr operator Node() const {
        return detail::make_id_node(name);
    }
    [[nodiscard]] constexpr auto for_() const -> Node {
        return attr.for_(name);
    }
    // Returns "#name" for use in CSS selectors (htmx targets, querySelector, etc.)
    [[nodiscard]] auto selector() const -> std::string {
        return detail::make_id_selector(name);
    }
};

// typed_id<T> — like id, but records the C++ type of the element's text content.
// Enables type-safe optimistic updates via htmx::optimistic(id, delta).
//   static constexpr html::typed_id<int>    k_count{"count"};
//   static constexpr html::typed_id<double> k_price{"price"};
//   static constexpr html::typed_id<bool>   k_liked{"liked-btn", "active"};
//   html::div{k_count, styles::counter_value, val}   → <div id="count">N</div>
//   htmx::optimistic(k_count, +1)                    → type-checked, correct JS
//   htmx::optimistic(k_liked)                        → toggles class "active"
template<typename T>
struct typed_id {
    std::string_view name;
    constexpr explicit typed_id(std::string_view n) : name(n) {}
    constexpr operator Node() const {
        return detail::make_id_node(name);
    }
    [[nodiscard]] constexpr auto for_() const -> Node {
        return attr.for_(name);
    }
    [[nodiscard]] auto selector() const -> std::string {
        return detail::make_id_selector(name);
    }
};

template<>
struct typed_id<bool> {
    std::string_view name;
    std::string_view cls;
    constexpr explicit typed_id(std::string_view n, std::string_view c) : name(n), cls(c) {}
    constexpr operator Node() const {
        return detail::make_id_node(name);
    }
    [[nodiscard]] constexpr auto for_() const -> Node {
        return attr.for_(name);
    }
    [[nodiscard]] auto selector() const -> std::string {
        return detail::make_id_selector(name);
    }
};

// ── tag generation ────────────────────────────────────────────────────────────
namespace detail {
constexpr auto split(std::initializer_list<Node> children) -> std::pair<std::string, std::string> {
    size_t attrs_len = 0;
    size_t classes_len = 0;
    size_t class_count = 0;
    size_t content_len = 0;
    std::string_view id_sv;
    for (const auto& c : children) {
        const std::string_view sv(c.str);
        if (sv.size() > 1 && sv[0] == ' ' && sv[1] == '.') {
            classes_len += sv.size() - 2;
            ++class_count;
        } else if (sv.size() > 1 && sv[0] == ' ' && sv[1] == '#') {
            id_sv = sv.substr(2);
        } else if (sv.starts_with(' ')) {
            attrs_len += sv.size();
        } else {
            content_len += sv.size();
        }
    }
    std::string attrs;
    attrs.reserve((id_sv.empty() ? 0 : 6 + id_sv.size()) +
                  (class_count == 0 ? 0 : 9 + classes_len + (class_count - 1)) + attrs_len);
    std::string content;
    content.reserve(content_len);
    if (!id_sv.empty()) {
        attrs.append(" id=\"");
        attrs.append(id_sv);
        attrs.push_back('"');
    }
    if (class_count > 0) {
        attrs.append(" class=\"");
        bool first = true;
        for (const auto& c : children) {
            const std::string_view sv(c.str);
            if (sv.size() > 1 && sv[0] == ' ' && sv[1] == '.') {
                if (!first) {
                    attrs.push_back(' ');
                }
                attrs.append(sv.substr(2));
                first = false;
            }
        }
        attrs.push_back('"');
    }
    for (const auto& c : children) {
        const std::string_view sv(c.str);
        if (sv.starts_with(' ')) {
            if (!(sv.size() > 1 && (sv[1] == '.' || sv[1] == '#'))) {
                attrs.append(sv);
            }
        } else {
            content.append(sv);
        }
    }
    return {std::move(attrs), std::move(content)};
}

// Lightweight child view for variadic elem(...) calls: borrows string literals / Node::str with zero allocation,
// only materializing an owned std::string when HTML escaping or number formatting is needed.
struct NodeView {
    std::string owned;
    std::string_view sv;

    constexpr NodeView(const Node& n) noexcept : sv(n.str) {}
    constexpr NodeView(std::string_view s) {
        if !consteval {
            if (!s.starts_with(' ') && sanitize::detail::find_first_html_special_simd(s, 0) == std::string_view::npos) {
                sv = s;
                return;
            }
        }
        owned = Node::escape_text(s);
        sv = owned;
    }
    constexpr NodeView(const std::string& s) : NodeView(std::string_view(s)) {}
    template<size_t N>
    constexpr NodeView(const char (&s)[N]) { // NOLINT(*-avoid-c-arrays)
        const std::string_view view(s, Node::bounded_len(s, N));
        if !consteval {
            const bool shorthand = view.starts_with(" #") || view.starts_with(" .");
            if ((shorthand || !view.starts_with(' ')) &&
                sanitize::detail::find_first_html_special_simd(view, 0) == std::string_view::npos) {
                sv = view;
                return;
            }
        }
        owned = Node::escape_literal(view);
        sv = owned;
    }
    template<size_t N>
    constexpr NodeView(char (&s)[N])
        : NodeView(std::string_view(s, Node::bounded_len(s, N))) {} // NOLINT(*-avoid-c-arrays)
    template<typename P>
        requires std::same_as<std::remove_cvref_t<P>, const char*> || std::same_as<std::remove_cvref_t<P>, char*>
    constexpr NodeView(P&& s) : NodeView(s != nullptr ? std::string_view(s) : std::string_view{}) {}
    constexpr NodeView(std::nullptr_t) noexcept {}
    template<std::integral T>
        requires(!std::is_same_v<T, bool>) && (!std::is_same_v<T, char>) && (!std::is_same_v<T, signed char>) &&
                (!std::is_same_v<T, unsigned char>)
    NodeView(T v) {
        // 22 holds any 64-bit integer and is the most a string keeps without allocating.
        owned.resize_and_overwrite(22, [v](char* buf, size_t cap) noexcept -> size_t {
            // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
            const auto [ptr, ec] = std::to_chars(buf, buf + cap, v);
            return ec == std::errc{} ? static_cast<size_t>(ptr - buf) : 0;
        });
        sv = owned;
    }
    template<typename T>
        requires std::convertible_to<const T&, std::string_view> && (!std::derived_from<std::decay_t<T>, Node>) &&
                 (!std::same_as<std::decay_t<T>, std::string>) && (!std::same_as<std::decay_t<T>, std::string_view>) &&
                 (!std::convertible_to<const T&, const char*>)
    NodeView(const T& v) : NodeView(std::string_view(v)) {}
    template<typename T>
        requires(!std::derived_from<std::decay_t<T>, Node>) && (!std::same_as<std::decay_t<T>, std::string>) &&
                    (!std::same_as<std::decay_t<T>, std::string_view>) &&
                    (!std::convertible_to<const T&, std::string_view>) && (!std::is_array_v<std::remove_cvref_t<T>>) &&
                    (!std::same_as<std::decay_t<T>, const char*>) && (!std::same_as<std::decay_t<T>, char*>) &&
                    (!std::same_as<std::decay_t<T>, std::nullptr_t>) &&
                    (!(std::integral<std::decay_t<T>> && !std::same_as<std::decay_t<T>, bool> &&
                       !std::same_as<std::decay_t<T>, char> && !std::same_as<std::decay_t<T>, signed char> &&
                       !std::same_as<std::decay_t<T>, unsigned char>))
    constexpr NodeView(T&& v) : owned(Node(std::forward<T>(v)).str), sv(owned) {}
};

// NOLINTBEGIN(cppcoreguidelines-pro-bounds-pointer-arithmetic,cppcoreguidelines-pro-bounds-avoid-unchecked-container-access)
template<typename Range>
constexpr auto tag_impl(std::string_view name, const Range& children) -> std::string {
    const auto get_sv = [](const auto& c) noexcept -> std::string_view {
        if constexpr (requires { c.sv; }) {
            return c.sv;
        } else {
            return c.str;
        }
    };
    const bool is_raw_text = (name == "script" || name == "style");
    if !consteval {
        if (!is_raw_text && children.size() == 1) {
            const std::string_view sv = get_sv(*children.begin());
            if (sv.empty() || sv[0] != ' ') {
                const size_t total = (name.size() * 2) + 5 + sv.size();
                std::string out;
                out.resize_and_overwrite(total, [&](char* buf, size_t /*cap*/) noexcept -> size_t {
                    char* p = buf;
                    *p++ = '<';
                    std::memcpy(p, name.data(), name.size());
                    p += name.size();
                    *p++ = '>';
                    if (!sv.empty()) {
                        std::memcpy(p, sv.data(), sv.size());
                        p += sv.size();
                    }
                    *p++ = '<';
                    *p++ = '/';
                    std::memcpy(p, name.data(), name.size());
                    p += name.size();
                    *p++ = '>';
                    return total;
                });
                return out;
            }
        } else if (!is_raw_text && children.size() == 2) {
            auto it = children.begin();
            const std::string_view sv0 = get_sv(*it++);
            const std::string_view sv1 = get_sv(*it);
            if (sv0.size() > 2 && sv0[0] == ' ' && sv0[1] == '.' && (sv1.empty() || sv1[0] != ' ')) {
                const size_t clen = sv0.size() - 2;
                const size_t total = (name.size() * 2) + 14 + clen + sv1.size();
                std::string out;
                out.resize_and_overwrite(total, [&](char* buf, size_t /*cap*/) noexcept -> size_t {
                    char* p = buf;
                    *p++ = '<';
                    std::memcpy(p, name.data(), name.size());
                    p += name.size();
                    std::memcpy(p, " class=\"", 8);
                    p += 8;
                    std::memcpy(p, sv0.data() + 2, clen);
                    p += clen;
                    *p++ = '"';
                    *p++ = '>';
                    if (!sv1.empty()) {
                        std::memcpy(p, sv1.data(), sv1.size());
                        p += sv1.size();
                    }
                    *p++ = '<';
                    *p++ = '/';
                    std::memcpy(p, name.data(), name.size());
                    p += name.size();
                    *p++ = '>';
                    return total;
                });
                return out;
            }
        }
    }

    size_t attrs_len = 0;
    size_t classes_len = 0;
    size_t class_count = 0;
    size_t content_len = 0;
    std::string_view id_sv;

    for (const auto& c : children) {
        const std::string_view sv = get_sv(c);
        if (!sv.empty() && sv[0] == ' ') {
            if (sv.size() > 1 && sv[1] == '.') {
                classes_len += sv.size() - 2;
                ++class_count;
            } else if (sv.size() > 1 && sv[1] == '#') {
                id_sv = sv.substr(2);
            } else {
                attrs_len += sv.size();
            }
        } else {
            content_len += sv.size();
        }
    }

    const size_t id_total = id_sv.empty() ? 0 : (6 + id_sv.size());
    const size_t cls_total = class_count == 0 ? 0 : (9 + classes_len + (class_count - 1));

    if !consteval {
        if (!is_raw_text) {
            const size_t total = 1 + name.size() + id_total + cls_total + attrs_len + 1 + content_len + 3 + name.size();
            std::string out;
            out.resize_and_overwrite(total, [&](char* buf, size_t /*cap*/) noexcept -> size_t {
                char* p = buf;
                *p++ = '<';
                std::memcpy(p, name.data(), name.size());
                p += name.size();
                if (!id_sv.empty()) {
                    std::memcpy(p, " id=\"", 5);
                    p += 5;
                    std::memcpy(p, id_sv.data(), id_sv.size());
                    p += id_sv.size();
                    *p++ = '"';
                }
                if (class_count > 0) {
                    std::memcpy(p, " class=\"", 8);
                    p += 8;
                    bool first = true;
                    for (const auto& c : children) {
                        const std::string_view sv = get_sv(c);
                        if (sv.size() > 1 && sv[0] == ' ' && sv[1] == '.') {
                            if (!first) {
                                *p++ = ' ';
                            }
                            const size_t clen = sv.size() - 2;
                            std::memcpy(p, sv.data() + 2, clen);
                            p += clen;
                            first = false;
                        }
                    }
                    *p++ = '"';
                }
                if (attrs_len > 0) {
                    for (const auto& c : children) {
                        const std::string_view sv = get_sv(c);
                        if (!sv.empty() && sv[0] == ' ' && !(sv.size() > 1 && (sv[1] == '.' || sv[1] == '#'))) {
                            std::memcpy(p, sv.data(), sv.size());
                            p += sv.size();
                        }
                    }
                }
                *p++ = '>';
                if (content_len > 0) {
                    for (const auto& c : children) {
                        const std::string_view sv = get_sv(c);
                        if (!sv.empty() && sv[0] != ' ') {
                            std::memcpy(p, sv.data(), sv.size());
                            p += sv.size();
                        }
                    }
                }
                *p++ = '<';
                *p++ = '/';
                std::memcpy(p, name.data(), name.size());
                p += name.size();
                *p++ = '>';
                return static_cast<size_t>(p - buf);
            });
            return out;
        }
    }

    std::string out;
    out.reserve(1 + name.size() + id_total + cls_total + attrs_len + 1 + content_len + 3 + name.size());
    out.push_back('<');
    out.append(name);
    if (!id_sv.empty()) {
        out.append(" id=\"");
        out.append(id_sv);
        out.push_back('"');
    }
    if (class_count > 0) {
        out.append(" class=\"");
        bool first = true;
        for (const auto& c : children) {
            const std::string_view sv = get_sv(c);
            if (sv.size() > 1 && sv[0] == ' ' && sv[1] == '.') {
                if (!first) {
                    out.push_back(' ');
                }
                out.append(sv.substr(2));
                first = false;
            }
        }
        out.push_back('"');
    }
    if (attrs_len > 0) {
        for (const auto& c : children) {
            const std::string_view sv = get_sv(c);
            if (sv.starts_with(' ') && !(sv.size() > 1 && (sv[1] == '.' || sv[1] == '#'))) {
                out.append(sv);
            }
        }
    }
    out.push_back('>');

    if (is_raw_text) {
        size_t content_children = 0;
        std::string_view single_sv;
        for (const auto& c : children) {
            const std::string_view sv = get_sv(c);
            if (!sv.starts_with(' ')) {
                single_sv = sv;
                ++content_children;
            }
        }
        if (content_children == 1) {
            append_escaped_closing_tag(out, single_sv, name);
        } else if (content_children > 1) {
            std::string raw_content;
            raw_content.reserve(content_len);
            for (const auto& c : children) {
                const std::string_view sv = get_sv(c);
                if (!sv.starts_with(' ')) {
                    raw_content.append(sv);
                }
            }
            append_escaped_closing_tag(out, raw_content, name);
        }
    } else if (content_len > 0) {
        for (const auto& c : children) {
            const std::string_view sv = get_sv(c);
            if (!sv.starts_with(' ')) {
                out.append(sv);
            }
        }
    }

    out.append("</");
    out.append(name);
    out.push_back('>');
    return out;
}

constexpr auto tag(std::string_view name, std::initializer_list<Node> children) -> std::string {
    return tag_impl(name, children);
}
// NOLINTEND(cppcoreguidelines-pro-bounds-pointer-arithmetic,cppcoreguidelines-pro-bounds-avoid-unchecked-container-access)

// NOLINTBEGIN(cppcoreguidelines-pro-bounds-pointer-arithmetic,cppcoreguidelines-pro-bounds-avoid-unchecked-container-access)
template<bool SelfClosing, typename Range>
constexpr auto empty_tag_impl(std::string_view name, const Range& children) -> std::string {
    const auto get_sv = [](const auto& c) noexcept -> std::string_view {
        if constexpr (requires { c.sv; }) {
            return c.sv;
        } else {
            return c.str;
        }
    };
    size_t attrs_len = 0;
    size_t classes_len = 0;
    size_t class_count = 0;
    std::string_view id_sv;

    for (const auto& c : children) {
        const std::string_view sv = get_sv(c);
        if (sv.size() > 1 && sv[0] == ' ' && sv[1] == '.') {
            classes_len += sv.size() - 2;
            ++class_count;
        } else if (sv.size() > 1 && sv[0] == ' ' && sv[1] == '#') {
            id_sv = sv.substr(2);
        } else if (!sv.empty() && sv[0] == ' ') {
            attrs_len += sv.size();
        }
    }

    const size_t id_total = id_sv.empty() ? 0 : (6 + id_sv.size());
    const size_t cls_total = class_count == 0 ? 0 : (9 + classes_len + (class_count - 1));
    const size_t close_len = SelfClosing ? 2 : 1;
    const size_t total = 1 + name.size() + id_total + cls_total + attrs_len + close_len;

    if !consteval {
        std::string out;
        out.resize_and_overwrite(total, [&](char* buf, size_t /*cap*/) noexcept -> size_t {
            char* p = buf;
            *p++ = '<';
            std::memcpy(p, name.data(), name.size());
            p += name.size();
            if (!id_sv.empty()) {
                std::memcpy(p, " id=\"", 5);
                p += 5;
                std::memcpy(p, id_sv.data(), id_sv.size());
                p += id_sv.size();
                *p++ = '"';
            }
            if (class_count > 0) {
                std::memcpy(p, " class=\"", 8);
                p += 8;
                bool first = true;
                for (const auto& c : children) {
                    const std::string_view sv = get_sv(c);
                    if (sv.size() > 1 && sv[0] == ' ' && sv[1] == '.') {
                        if (!first) {
                            *p++ = ' ';
                        }
                        const size_t clen = sv.size() - 2;
                        std::memcpy(p, sv.data() + 2, clen);
                        p += clen;
                        first = false;
                    }
                }
                *p++ = '"';
            }
            if (attrs_len > 0) {
                for (const auto& c : children) {
                    const std::string_view sv = get_sv(c);
                    if (!sv.empty() && sv[0] == ' ' && !(sv.size() > 1 && (sv[1] == '.' || sv[1] == '#'))) {
                        std::memcpy(p, sv.data(), sv.size());
                        p += sv.size();
                    }
                }
            }
            if constexpr (SelfClosing) {
                *p++ = '/';
            }
            *p++ = '>';
            return static_cast<size_t>(p - buf);
        });
        return out;
    }

    std::string out;
    out.reserve(total);
    out.push_back('<');
    out.append(name);
    if (!id_sv.empty()) {
        out.append(" id=\"");
        out.append(id_sv);
        out.push_back('"');
    }
    if (class_count > 0) {
        out.append(" class=\"");
        bool first = true;
        for (const auto& c : children) {
            const std::string_view sv = get_sv(c);
            if (sv.size() > 1 && sv[0] == ' ' && sv[1] == '.') {
                if (!first) {
                    out.push_back(' ');
                }
                out.append(sv.substr(2));
                first = false;
            }
        }
        out.push_back('"');
    }
    if (attrs_len > 0) {
        for (const auto& c : children) {
            const std::string_view sv = get_sv(c);
            if (sv.starts_with(' ') && !(sv.size() > 1 && (sv[1] == '.' || sv[1] == '#'))) {
                out.append(sv);
            }
        }
    }
    if constexpr (SelfClosing) {
        out.append("/>");
    } else {
        out.push_back('>');
    }
    return out;
}
// NOLINTEND(cppcoreguidelines-pro-bounds-pointer-arithmetic,cppcoreguidelines-pro-bounds-avoid-unchecked-container-access)

constexpr auto void_tag(std::string_view name, std::initializer_list<Node> children) -> std::string {
    return empty_tag_impl<false>(name, children);
}

constexpr auto self_closing_tag(std::string_view name, std::initializer_list<Node> children) -> std::string {
    return empty_tag_impl<true>(name, children);
}
} // namespace detail

// ── components ────────────────────────────────────────────────────────────────
template<fixed_string Tag>
struct elem : Node {
    static constexpr std::string_view kTagName{Tag.value.data(), Tag.value.size() - 1};

    constexpr elem(std::initializer_list<Node> c) : Node{raw_tag{}, detail::tag(kTagName, c)} {}

    template<typename... Args>
    constexpr elem(Args&&... args) : Node{raw_tag{}, build_variadic(std::forward<Args>(args)...)} {}

private:
    // "<td>", "<td class=\"" and "</td>" as compile-time arrays: copying a piece whose length the
    // compiler knows is a few stores, where tag_impl, given the name at run time, calls memcpy.
    static constexpr std::size_t kNameLen = Tag.value.size() - 1;
    template<std::size_t Extra>
    static constexpr auto piece(std::string_view before, std::string_view after) -> std::array<char, kNameLen + Extra> {
        std::array<char, kNameLen + Extra> out{};
        auto it = std::ranges::copy(before, out.begin()).out;
        it = std::ranges::copy(kTagName, it).out;
        std::ranges::copy(after, it);
        return out;
    }
    static constexpr auto kOpen = piece<2>("<", ">");
    static constexpr auto kOpenClass = piece<9>("<", " class=\"");
    static constexpr auto kClose = piece<3>("</", ">");
    static constexpr bool kRawText = kTagName == "script" || kTagName == "style";

    template<typename... Args>
    static constexpr auto build_variadic(Args&&... args) -> std::string {
        const std::array<detail::NodeView, sizeof...(Args)> views{detail::NodeView(std::forward<Args>(args))...};
        // The two commonest shapes, td("text") and td(" .cls", child), written the way tag_impl writes them.
        // NOLINTBEGIN(cppcoreguidelines-pro-bounds-pointer-arithmetic)
        if !consteval {
            if constexpr (!kRawText && sizeof...(Args) == 1) {
                const std::string_view body = std::get<0>(views).sv;
                if (body.empty() || body.front() != ' ') {
                    std::string out;
                    out.resize_and_overwrite(
                        kOpen.size() + body.size() + kClose.size(), [&](char* buf, size_t n) noexcept -> size_t {
                            std::memcpy(buf, kOpen.data(), kOpen.size());
                            if (!body.empty()) { // an empty view may hold no pointer
                                std::memcpy(buf + kOpen.size(), body.data(), body.size());
                            }
                            std::memcpy(buf + kOpen.size() + body.size(), kClose.data(), kClose.size());
                            return n;
                        });
                    return out;
                }
            } else if constexpr (!kRawText && sizeof...(Args) == 2) {
                const std::string_view cls = std::get<0>(views).sv;
                const std::string_view body = std::get<1>(views).sv;
                if (cls.size() > 2 && cls[0] == ' ' && cls[1] == '.' && (body.empty() || body.front() != ' ')) {
                    const std::string_view name = cls.substr(2);
                    std::string out;
                    out.resize_and_overwrite(kOpenClass.size() + name.size() + 2 + body.size() + kClose.size(),
                                             [&](char* buf, size_t n) noexcept -> size_t {
                                                 char* p = buf;
                                                 std::memcpy(p, kOpenClass.data(), kOpenClass.size());
                                                 p += kOpenClass.size();
                                                 std::memcpy(p, name.data(), name.size());
                                                 p += name.size();
                                                 *p++ = '"';
                                                 *p++ = '>';
                                                 if (!body.empty()) {
                                                     std::memcpy(p, body.data(), body.size());
                                                     p += body.size();
                                                 }
                                                 std::memcpy(p, kClose.data(), kClose.size());
                                                 return n;
                                             });
                    return out;
                }
            }
        }
        // NOLINTEND(cppcoreguidelines-pro-bounds-pointer-arithmetic)
        return detail::tag_impl(kTagName, views);
    }
};

template<fixed_string Tag>
struct void_elem : Node {
    static constexpr std::string_view kTagName{Tag.value.data(), Tag.value.size() - 1};

    constexpr void_elem(std::initializer_list<Node> c = {}) : Node{raw_tag{}, detail::void_tag(kTagName, c)} {}

    template<typename... Args>
    constexpr void_elem(Args&&... args) : Node{raw_tag{}, build_variadic(std::forward<Args>(args)...)} {}

private:
    template<typename... Args>
    static constexpr auto build_variadic(Args&&... args) -> std::string {
        const std::array<detail::NodeView, sizeof...(Args)> views{detail::NodeView(std::forward<Args>(args))...};
        return detail::empty_tag_impl<false>(kTagName, views);
    }
};

// ── elements ──────────────────────────────────────────────────────────────────
using div = elem<"div">;
using span = elem<"span">;
using p = elem<"p">;
using h1 = elem<"h1">;
using h2 = elem<"h2">;
using h3 = elem<"h3">;
using h4 = elem<"h4">;
using h5 = elem<"h5">;
using h6 = elem<"h6">;
using ul = elem<"ul">;
using ol = elem<"ol">;
using li = elem<"li">;
using a = elem<"a">;
using em = elem<"em">;
using strong = elem<"strong">;
using pre = elem<"pre">;
using code = elem<"code">;
using form = elem<"form">;
using label = elem<"label">;
using select = elem<"select">;
using option = elem<"option">;
using textarea = elem<"textarea">;
using button = elem<"button">;
using input = void_elem<"input">;

// Typed input variants — pre-inject type="..." so callers never pass it as a string.
struct checkbox : void_elem<"input"> {
    template<typename... Args>
    constexpr checkbox(Args&&... args)
        : void_elem<"input">(Node{raw_tag{}, " type=\"checkbox\""}, std::forward<Args>(args)...) {}
};
struct submit : elem<"button"> {
    template<typename... Args>
    constexpr submit(Args&&... args)
        : elem<"button">(Node{raw_tag{}, " type=\"submit\""}, std::forward<Args>(args)...) {}
};
struct file_input : void_elem<"input"> {
    template<typename... Args>
    constexpr file_input(Args&&... args)
        : void_elem<"input">(Node{raw_tag{}, " type=\"file\""}, std::forward<Args>(args)...) {}
};
struct search_input : void_elem<"input"> {
    template<typename... Args>
    constexpr search_input(Args&&... args)
        // NOLINTEND(*-explicit-constructor)
        : void_elem<"input">(Node{raw_tag{}, " type=\"search\""}, std::forward<Args>(args)...) {}
};
using br = void_elem<"br">;
using hr = void_elem<"hr">;
using head = elem<"head">;
using body = elem<"body">;
using title = elem<"title">;
using style = elem<"style">;
using script = elem<"script">;
using meta = void_elem<"meta">;
using link = void_elem<"link">;
using header = elem<"header">;
using footer = elem<"footer">;
using nav = elem<"nav">;
using section = elem<"section">;
using article = elem<"article">;
using aside = elem<"aside">;
using table = elem<"table">;
using thead = elem<"thead">;
using tbody = elem<"tbody">;
using tfoot = elem<"tfoot">;
using tr = elem<"tr">;
using th = elem<"th">;
using td = elem<"td">;
using main_el = elem<"main">;
using section_el = section;
using figure = elem<"figure">;
using figcaption = elem<"figcaption">;
using img = void_elem<"img">;
using details = elem<"details">;
using summary = elem<"summary">;
using dialog = elem<"dialog">;
using kbd = elem<"kbd">;
using abbr = elem<"abbr">;
using mark = elem<"mark">;
using small_ = elem<"small">;
using del_ = elem<"del">;
using ins = elem<"ins">;
using blockquote = elem<"blockquote">;
using address = elem<"address">;
using picture = elem<"picture">;
using source = void_elem<"source">;
using time_el = elem<"time">;
using fieldset = elem<"fieldset">;
using legend = elem<"legend">;
using progress = elem<"progress">;
using meter = elem<"meter">;
using output = elem<"output">;
using datalist = elem<"datalist">;
using caption = elem<"caption">;
using b = elem<"b">;
using dl = elem<"dl">;
using dt = elem<"dt">;
using dd = elem<"dd">;

// ── inline style ─────────────────────────────────────────────────────────────
// A style attribute built from numbers: html::div{html::inline_style{}.var("x", pct, "%").prop("top", y, "px")}
// gives style="--x:12.5%;top:40px". Values are escaped; numbers go through num().
class inline_style {
public:
    auto var(std::string_view name, double v, std::string_view unit = "", int decimals = 2) -> inline_style& {
        std::string key;
        key.reserve(2 + name.size());
        key.append("--");
        key.append(name);
        return add(std::move(key), num(v, decimals) + std::string(unit));
    }
    auto var(std::string_view name, std::string_view v) -> inline_style& {
        std::string key;
        key.reserve(2 + name.size());
        key.append("--");
        key.append(name);
        return add(std::move(key), std::string(v));
    }
    auto prop(std::string_view name, double v, std::string_view unit = "", int decimals = 2) -> inline_style& {
        return add(name, num(v, decimals) + std::string(unit));
    }
    auto prop(std::string_view name, std::string_view v) -> inline_style& {
        return add(name, std::string(v));
    }
    [[nodiscard]] auto str() const -> const std::string& {
        return css_;
    }
    // NOLINTBEGIN(*-explicit-constructor): implicit on purpose, the html DSL builds nodes and attributes from plain
    // values
    operator Node() const {
        // NOLINTEND(*-explicit-constructor)
        return attr("style", css_);
    }

private:
    auto add(std::string_view name, const std::string& v) -> inline_style& {
        if (!css_.empty()) {
            css_ += ';';
        }
        css_ += name;
        css_ += ':';
        css_ += v;
        return *this;
    }
    std::string css_;
};

// ── join (exact-size concatenation of a range of Nodes, zero extra copies) ───
template<std::ranges::forward_range Range>
    requires std::same_as<std::remove_cvref_t<std::ranges::range_value_t<Range>>, Node>
[[nodiscard]] auto join(const Range& items) -> Node {
    size_t total = 0;
    for (const auto& n : items) {
        total += n.str.size();
    }
    std::string out;
    out.reserve(total);
    for (const auto& n : items) {
        out.append(n.str);
    }
    return raw(std::move(out));
}

// ── list ──────────────────────────────────────────────────────────────────────
template<std::ranges::range Range, typename Fn>
auto list(Range&& range, Fn fn) -> Node {
    std::string result;
    if constexpr (std::ranges::sized_range<Range>) {
        result.reserve(std::ranges::size(range) * 64);
    }
    for (auto&& item : std::forward<Range>(range)) {
        decltype(auto) rendered = std::invoke(fn, item); // called once per item, so never forwarded
        if constexpr (std::same_as<std::remove_cvref_t<decltype(rendered)>, Node>) {
            result.append(rendered.str);
        } else if constexpr (std::convertible_to<decltype(rendered), std::string_view>) {
            if constexpr (std::is_pointer_v<std::remove_cvref_t<decltype(rendered)>>) {
                if (rendered != nullptr) {
                    result.append(std::string_view(rendered));
                }
            } else {
                result.append(std::string_view(rendered)); // a string the callback built is its markup
            }
        } else {
            const Node n(std::forward<decltype(rendered)>(rendered));
            result.append(n.str);
        }
    }
    return raw(std::move(result));
}

template<typename Element, std::ranges::range Range>
auto list(Range&& range) -> Node {
    return list(std::forward<Range>(range),
                [](auto&& item) -> Node { return Element{std::forward<decltype(item)>(item)}; });
}

// ── classes ───────────────────────────────────────────────────────────────────
template<typename... Args>
auto classes(Args&&... args) -> Node {
    if constexpr (sizeof...(Args) == 0) {
        return {};
    } else {
        const std::array<std::string_view, sizeof...(Args)> views{std::string_view(args)...};
        std::size_t est = 2;
        for (const auto s : views) {
            if (!s.empty()) {
                est += s.size() + 1;
            }
        }
        if (est == 2) {
            return {};
        }
        std::string result;
        result.reserve(est);
        result.append(" .", 2);
        bool first = true;
        for (const auto s : views) {
            if (!s.empty()) {
                if (!first) {
                    result.push_back(' ');
                }
                sanitize::append_html_escaped(result, s);
                first = false;
            }
        }
        return raw(std::move(result));
    }
}

// ── Buf (single-buffer HTML/SVG writer: raw cursor into one std::string, zero intermediate allocs) ──
// NOLINTBEGIN(cppcoreguidelines-pro-bounds-pointer-arithmetic,cppcoreguidelines-pro-bounds-avoid-unchecked-container-access,cppcoreguidelines-pro-bounds-constant-array-index)
class Buf {
public:
    explicit Buf(std::size_t reserve_bytes = 256) {
        const std::size_t cap = std::max<std::size_t>(reserve_bytes, 64);
        out_.resize_and_overwrite(cap, [](char*, std::size_t n) noexcept -> std::size_t { return n; });
        cur_ = out_.data();
        end_ = cur_ + out_.size();
    }
    Buf(const Buf&) = delete;
    auto operator=(const Buf&) -> Buf& = delete;
    Buf(Buf&& o) noexcept {
        const std::size_t used = o.cur_ != nullptr ? o.size() : 0;
        out_ = std::move(o.out_);
        cur_ = o.cur_ != nullptr ? out_.data() + used : nullptr;
        end_ = o.cur_ != nullptr ? out_.data() + out_.size() : nullptr;
        o.cur_ = nullptr;
        o.end_ = nullptr;
    }
    auto operator=(Buf&& o) noexcept -> Buf& {
        if (this != &o) {
            const std::size_t used = o.cur_ != nullptr ? o.size() : 0;
            out_ = std::move(o.out_);
            cur_ = o.cur_ != nullptr ? out_.data() + used : nullptr;
            end_ = o.cur_ != nullptr ? out_.data() + out_.size() : nullptr;
            o.cur_ = nullptr;
            o.end_ = nullptr;
        }
        return *this;
    }
    ~Buf() = default;

    auto reserve(std::size_t n) -> Buf& {
        const std::size_t used = size();
        if (n > out_.size()) {
            grow_to(n, used);
        }
        return *this;
    }

    template<std::size_t N>
    auto open(const char (&tag)[N]) -> Buf& { // NOLINT(*-avoid-c-arrays)
        constexpr std::size_t len = N - 1;
        ensure(len + 1);
        *cur_++ = '<';
        if constexpr (len > 0) {
            std::memcpy(cur_, tag, len);
            cur_ += len;
        }
        return *this;
    }

    auto open(std::string_view tag) -> Buf& {
        ensure(tag.size() + 1);
        *cur_++ = '<';
        copy_raw(tag);
        return *this;
    }

    auto gt() -> Buf& {
        ensure(1);
        *cur_++ = '>';
        return *this;
    }

    auto self_close() -> Buf& {
        ensure(2);
        *cur_++ = '/';
        *cur_++ = '>';
        return *this;
    }

    template<std::size_t N>
    auto close(const char (&tag)[N]) -> Buf& { // NOLINT(*-avoid-c-arrays)
        constexpr std::size_t len = N - 1;
        ensure(len + 3);
        *cur_++ = '<';
        *cur_++ = '/';
        if constexpr (len > 0) {
            std::memcpy(cur_, tag, len);
            cur_ += len;
        }
        *cur_++ = '>';
        return *this;
    }

    auto close(std::string_view tag) -> Buf& {
        ensure(tag.size() + 3);
        *cur_++ = '<';
        *cur_++ = '/';
        copy_raw(tag);
        *cur_++ = '>';
        return *this;
    }

    auto cls(std::string_view v) -> Buf& {
        ensure(9);
        std::memcpy(cur_, " class=\"", 8);
        cur_ += 8;
        append_escaped(v);
        ensure(1);
        *cur_++ = '"';
        return *this;
    }

    auto id(std::string_view v) -> Buf& {
        ensure(6);
        std::memcpy(cur_, " id=\"", 5);
        cur_ += 5;
        append_escaped(v);
        ensure(1);
        *cur_++ = '"';
        return *this;
    }

    auto href(std::string_view v) -> Buf& {
        return attr_unchecked("href", sanitize::safe_url_view(v));
    }

    auto src(std::string_view v) -> Buf& {
        return attr_unchecked("src", sanitize::safe_url_view(v));
    }

    auto attr_unchecked(std::string_view name, std::string_view val) -> Buf& {
        ensure(name.size() + 4);
        *cur_++ = ' ';
        copy_raw(name);
        *cur_++ = '=';
        *cur_++ = '"';
        append_escaped(val);
        ensure(1);
        *cur_++ = '"';
        return *this;
    }

    template<std::integral T>
        requires(!std::is_same_v<T, bool>) && (!std::is_same_v<T, char>) && (!std::is_same_v<T, signed char>) &&
                (!std::is_same_v<T, unsigned char>)
    auto attr_unchecked(std::string_view name, T val) -> Buf& {
        ensure(name.size() + 28);
        *cur_++ = ' ';
        copy_raw(name);
        *cur_++ = '=';
        *cur_++ = '"';
        const auto [ptr, ec] = std::to_chars(cur_, cur_ + 24, val);
        if (ec == std::errc{}) {
            cur_ = ptr;
        }
        *cur_++ = '"';
        return *this;
    }

    auto attr_unchecked(std::string_view name, double val, int decimals = 3) -> Buf& {
        ensure(name.size() + 4);
        *cur_++ = ' ';
        copy_raw(name);
        *cur_++ = '=';
        *cur_++ = '"';
        append_double(val, decimals);
        ensure(1);
        *cur_++ = '"';
        return *this;
    }

    auto attr(std::string_view name, std::string_view val) -> Buf& {
        if (detail::is_valid_attr_name(name)) {
            return attr_unchecked(name, val);
        }
        return *this;
    }

    template<std::integral T>
        requires(!std::is_same_v<T, bool>) && (!std::is_same_v<T, char>) && (!std::is_same_v<T, signed char>) &&
                (!std::is_same_v<T, unsigned char>)
    auto attr(std::string_view name, T val) -> Buf& {
        if (detail::is_valid_attr_name(name)) {
            return attr_unchecked(name, val);
        }
        return *this;
    }

    auto attr(std::string_view name, double val, int decimals = 3) -> Buf& {
        if (detail::is_valid_attr_name(name)) {
            return attr_unchecked(name, val, decimals);
        }
        return *this;
    }

    auto text(std::string_view s) -> Buf& {
        append_escaped(s);
        return *this;
    }

    template<std::size_t N>
    auto raw(const char (&s)[N]) -> Buf& { // NOLINT(*-avoid-c-arrays)
        constexpr std::size_t len = N - 1;
        if constexpr (len > 0) {
            ensure(len);
            std::memcpy(cur_, s, len);
            cur_ += len;
        }
        return *this;
    }

    template<std::integral T>
        requires(!std::is_same_v<T, bool>) && (!std::is_same_v<T, char>) && (!std::is_same_v<T, signed char>) &&
                (!std::is_same_v<T, unsigned char>)
    auto text(T val) -> Buf& {
        ensure(24);
        const auto [ptr, ec] = std::to_chars(cur_, cur_ + 24, val);
        if (ec == std::errc{}) {
            cur_ = ptr;
        }
        return *this;
    }

    auto text(double val, int decimals = 3) -> Buf& {
        append_double(val, decimals);
        return *this;
    }

    auto raw(std::string_view s) -> Buf& {
        ensure(s.size());
        copy_raw(s);
        return *this;
    }

    template<std::derived_from<Node> N>
    auto raw(const N& n) -> Buf& {
        return raw(std::string_view(n.str));
    }

    [[nodiscard]] auto size() const noexcept -> std::size_t {
        return static_cast<std::size_t>(cur_ - out_.data());
    }

    [[nodiscard]] auto view() const noexcept -> std::string_view {
        return {out_.data(), size()};
    }

    [[nodiscard]] auto str() && -> std::string {
        out_.resize(size());
        cur_ = nullptr;
        end_ = nullptr;
        return std::move(out_);
    }

    [[nodiscard]] auto node() && -> Node {
        return html::raw(std::move(*this).str());
    }

private:
    void ensure(std::size_t need) {
        if (static_cast<std::size_t>(end_ - cur_) < need) [[unlikely]] {
            const std::size_t used = size();
            grow_to(std::max(used + need, out_.size() * 2), used);
        }
    }

    void grow_to(std::size_t new_cap, std::size_t used) {
        out_.resize(used);
        out_.reserve(new_cap);
        out_.resize_and_overwrite(out_.capacity(), [](char*, std::size_t n) noexcept -> std::size_t { return n; });
        cur_ = out_.data() + used;
        end_ = out_.data() + out_.size();
    }

    void copy_raw(std::string_view s) noexcept {
        if (!s.empty()) {
            std::memcpy(cur_, s.data(), s.size());
            cur_ += s.size();
        }
    }

    void append_escaped(std::string_view s) {
        if (s.empty()) {
            return;
        }
        const std::size_t first = sanitize::detail::find_first_html_special_simd(s, 0);
        if (first == std::string_view::npos) {
            ensure(s.size());
            std::memcpy(cur_, s.data(), s.size());
            cur_ += s.size();
            return;
        }
        const std::size_t rem = s.size() - first;
        if (rem <= 1024) {
            ensure(first + (rem * 6));
            if (first > 0) {
                std::memcpy(cur_, s.data(), first);
                cur_ += first;
            }
            for (std::size_t i = first; i < s.size(); ++i) {
                const char c = s[i];
                switch (c) {
                    case '&':
                        std::memcpy(cur_, "&amp;", 5);
                        cur_ += 5;
                        break;
                    case '<':
                        std::memcpy(cur_, "&lt;", 4);
                        cur_ += 4;
                        break;
                    case '>':
                        std::memcpy(cur_, "&gt;", 4);
                        cur_ += 4;
                        break;
                    case '"':
                        std::memcpy(cur_, "&quot;", 6);
                        cur_ += 6;
                        break;
                    case '\'':
                        std::memcpy(cur_, "&#39;", 5);
                        cur_ += 5;
                        break;
                    default:
                        *cur_++ = c;
                        break;
                }
            }
            return;
        }
        const std::size_t used = size();
        out_.resize(used);
        sanitize::append_html_escaped_simd(out_, s);
        const std::size_t new_used = out_.size();
        out_.resize_and_overwrite(out_.capacity(), [](char*, std::size_t n) noexcept -> std::size_t { return n; });
        cur_ = out_.data() + new_used;
        end_ = out_.data() + out_.size();
    }

    void append_double(double val, int decimals) {
        const std::size_t used = size();
        out_.resize(used);
        append_num(out_, val, decimals);
        const std::size_t new_used = out_.size();
        out_.resize_and_overwrite(out_.capacity(), [](char*, std::size_t n) noexcept -> std::size_t { return n; });
        cur_ = out_.data() + new_used;
        end_ = out_.data() + out_.size();
    }

    std::string out_;
    char* cur_ = nullptr;
    char* end_ = nullptr;
};
// NOLINTEND(cppcoreguidelines-pro-bounds-pointer-arithmetic,cppcoreguidelines-pro-bounds-avoid-unchecked-container-access,cppcoreguidelines-pro-bounds-constant-array-index)

} // namespace html
