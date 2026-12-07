#pragma once

#include "sanitize.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <concepts>
#include <format>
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
        const bool lead_sp = s.starts_with(' ');
        if (!lead_sp && s.find_first_of("&<>\"'") == std::string_view::npos) {
            return std::string(s);
        }
        std::string out;
        out.reserve(s.size() + (lead_sp ? 5 : 16));
        if (lead_sp) {
            out.append("&#32;");
            sanitize::append_html_escaped(out, s.substr(1));
        } else {
            sanitize::append_html_escaped(out, s);
        }
        return out;
    }

    std::string str;

    constexpr Node() = default;
    constexpr Node(const std::string& s) : str(escape_text(s)) {}
    constexpr Node(std::string_view s) : str(escape_text(s)) {}
    // Literals may use the " #id" and " .class" shorthand. Runtime strings never can.
    constexpr Node(const char* s) : str(escape_cstr(s)) {}

    static constexpr auto escape_cstr(const char* s) -> std::string {
        if (s == nullptr) {
            return {};
        }
        const std::string_view sv(s);
        if (sv.starts_with(" #") || sv.starts_with(" .")) {
            return sanitize::html_escape(sv);
        }
        return escape_text(sv);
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
    Node(T v) : str(std::format("{}", v)) {}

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
// Shortest text for a number, rounded to `decimals` places: 12.5, 3, -0.25. Never "1e+06".
inline auto num(double v, int decimals = 3) -> std::string {
    if (!std::isfinite(v)) {
        return "0";
    }
    const int prec = std::clamp(decimals, 0, 20);
    std::string s = std::format("{:.{}f}", v, prec);
    if (s.contains('.')) {
        s.erase(s.find_last_not_of('0') + 1);
        if (s.back() == '.') {
            s.pop_back();
        }
    }
    if (s == "-0") {
        s = "0";
    }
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
    std::string result;
    const auto append = [&result](auto&& arg) -> auto {
        result.append(std::string(Node(std::forward<decltype(arg)>(arg))));
    };
    (append(std::forward<Args>(args)), ...);
    return Node{raw_tag{}, std::move(result)};
}

namespace detail {
constexpr auto is_valid_attr_char(char c) -> bool {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_' ||
           c == ':' || c == '.';
}

constexpr auto is_valid_attr_name(std::string_view name) -> bool {
    return !name.empty() && std::ranges::all_of(name, is_valid_attr_char);
}

constexpr auto ascii_lower(char c) -> char {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

// Neutralizes </tag_name (case-insensitive) inside raw-text elements (<script>, <style>) so content cannot break out.
constexpr auto escape_closing_tag(std::string_view content, std::string_view tag_name) -> std::string {
    std::string out;
    out.reserve(content.size());
    const size_t needle_len = 2 + tag_name.size();
    for (size_t i = 0; i < content.size(); ++i) {
        if (content.at(i) == '<' && i + needle_len <= content.size() && content.at(i + 1) == '/') {
            bool match = true;
            for (size_t j = 0; j < tag_name.size(); ++j) {
                if (ascii_lower(content.at(i + 2 + j)) != ascii_lower(tag_name.at(j))) {
                    match = false;
                    break;
                }
            }
            if (match) {
                out += "<\\/";
                ++i; // skip '/'
                continue;
            }
        }
        out += content.at(i);
    }
    return out;
}
} // namespace detail

struct attr_t {
    constexpr auto operator()(std::string_view name, const attr_value& value) const -> Node {
        if (!detail::is_valid_attr_name(name)) {
            return {};
        }
        std::string out;
        out.reserve(name.size() + value.s.size() + 4);
        out.push_back(' ');
        out.append(name);
        out.append("=\"");
        sanitize::append_html_escaped(out, value.s);
        out.push_back('"');
        return Node{raw_tag{}, std::move(out)};
    }

    // Common Attributes
    [[nodiscard]] constexpr auto id(const attr_value& v) const {
        return (*this)("id", v);
    }
    [[nodiscard]] constexpr auto name(const attr_value& v) const {
        return (*this)("name", v);
    }
    [[nodiscard]] constexpr auto type(const attr_value& v) const {
        return (*this)("type", v);
    }
    [[nodiscard]] constexpr auto value(const attr_value& v) const {
        return (*this)("value", v);
    }
    [[nodiscard]] constexpr auto placeholder(const attr_value& v) const {
        return (*this)("placeholder", v);
    }
    [[nodiscard]] auto href(const attr_value& v) const {
        return (*this)("href", sanitize::safe_url(v.s));
    }
    [[nodiscard]] auto src(const attr_value& v) const {
        return (*this)("src", sanitize::safe_url(v.s));
    }
    [[nodiscard]] constexpr auto for_(const attr_value& v) const {
        return (*this)("for", v);
    }
    [[nodiscard]] constexpr auto style(const attr_value& v) const {
        return (*this)("style", v);
    }
    [[nodiscard]] constexpr auto title(const attr_value& v) const {
        return (*this)("title", v);
    }
    [[nodiscard]] constexpr auto width(const attr_value& v) const {
        return (*this)("width", v);
    }
    [[nodiscard]] constexpr auto height(const attr_value& v) const {
        return (*this)("height", v);
    }
    [[nodiscard]] constexpr auto alt(const attr_value& v) const {
        return (*this)("alt", v);
    }
    [[nodiscard]] constexpr auto loading(const attr_value& v) const {
        return (*this)("loading", v);
    }
    [[nodiscard]] constexpr auto rel(const attr_value& v) const {
        return (*this)("rel", v);
    }
    [[nodiscard]] constexpr auto target(const attr_value& v) const {
        return (*this)("target", v);
    }
    [[nodiscard]] constexpr auto charset(const attr_value& v) const {
        return (*this)("charset", v);
    }
    [[nodiscard]] constexpr auto content(const attr_value& v) const {
        return (*this)("content", v);
    }
    [[nodiscard]] constexpr auto method(const attr_value& v) const {
        return (*this)("method", v);
    }
    [[nodiscard]] auto action(const attr_value& v) const {
        return (*this)("action", sanitize::safe_url(v.s));
    }
    [[nodiscard]] constexpr auto autocomplete(const attr_value& v) const {
        return (*this)("autocomplete", v);
    }
    [[nodiscard]] constexpr auto enctype(const attr_value& v) const {
        return (*this)("enctype", v);
    }
    [[nodiscard]] constexpr auto accept(const attr_value& v) const {
        return (*this)("accept", v);
    }
    [[nodiscard]] constexpr auto min(const attr_value& v) const {
        return (*this)("min", v);
    }
    [[nodiscard]] constexpr auto max(const attr_value& v) const {
        return (*this)("max", v);
    }
    [[nodiscard]] constexpr auto maxlength(const attr_value& v) const {
        return (*this)("maxlength", v);
    }
    [[nodiscard]] constexpr auto step(const attr_value& v) const {
        return (*this)("step", v);
    }
    [[nodiscard]] constexpr auto class_(const attr_value& v) const {
        return (*this)("class", v);
    }
    [[nodiscard]] auto data(std::string_view key, const attr_value& value) const -> Node {
        if (!detail::is_valid_attr_name(key)) {
            return {};
        }
        return (*this)(std::format("data-{}", key), value);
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
        return (*this)(std::format("aria-{}", name), v);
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
struct id {
    std::string_view name;
    constexpr explicit id(std::string_view n) : name(n) {}
    // NOLINTBEGIN(*-explicit-constructor): implicit on purpose, the html DSL builds nodes and attributes from plain
    // values
    constexpr operator Node() const {
        return Node{raw_tag{}, std::format(" #{}", sanitize::html_escape(name))};
    }
    [[nodiscard]] constexpr auto for_() const -> Node {
        return attr.for_(name);
    }
    // Returns "#name" for use in CSS selectors (htmx targets, querySelector, etc.)
    [[nodiscard]] auto selector() const -> std::string {
        return std::format("#{}", name);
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
        return Node{raw_tag{}, std::format(" #{}", sanitize::html_escape(name))};
    }
    [[nodiscard]] constexpr auto for_() const -> Node {
        return attr.for_(name);
    }
    [[nodiscard]] auto selector() const -> std::string {
        return std::format("#{}", name);
    }
};

template<>
struct typed_id<bool> {
    std::string_view name;
    std::string_view cls;
    constexpr explicit typed_id(std::string_view n, std::string_view c) : name(n), cls(c) {}
    constexpr operator Node() const {
        return Node{raw_tag{}, std::format(" #{}", sanitize::html_escape(name))};
    }
    [[nodiscard]] constexpr auto for_() const -> Node {
        return attr.for_(name);
    }
    [[nodiscard]] auto selector() const -> std::string {
        return std::format("#{}", name);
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

constexpr auto tag(std::string_view name, std::initializer_list<Node> children) -> std::string {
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

    const size_t id_total = id_sv.empty() ? 0 : (6 + id_sv.size());
    const size_t cls_total = class_count == 0 ? 0 : (9 + classes_len + (class_count - 1));
    const bool is_raw_text = (name == "script" || name == "style");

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
            const std::string_view sv(c.str);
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
    for (const auto& c : children) {
        const std::string_view sv(c.str);
        if (sv.starts_with(' ') && !(sv.size() > 1 && (sv[1] == '.' || sv[1] == '#'))) {
            out.append(sv);
        }
    }
    out.push_back('>');

    if (is_raw_text) {
        std::string raw_content;
        raw_content.reserve(content_len);
        for (const auto& c : children) {
            const std::string_view sv(c.str);
            if (!sv.starts_with(' ')) {
                raw_content.append(sv);
            }
        }
        out.append(escape_closing_tag(raw_content, name));
    } else {
        for (const auto& c : children) {
            const std::string_view sv(c.str);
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

constexpr auto void_tag(std::string_view name, std::initializer_list<Node> children) -> std::string {
    size_t attrs_len = 0;
    size_t classes_len = 0;
    size_t class_count = 0;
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
        }
    }

    const size_t id_total = id_sv.empty() ? 0 : (6 + id_sv.size());
    const size_t cls_total = class_count == 0 ? 0 : (9 + classes_len + (class_count - 1));

    std::string out;
    out.reserve(1 + name.size() + id_total + cls_total + attrs_len + 1);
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
            const std::string_view sv(c.str);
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
    for (const auto& c : children) {
        const std::string_view sv(c.str);
        if (sv.starts_with(' ') && !(sv.size() > 1 && (sv[1] == '.' || sv[1] == '#'))) {
            out.append(sv);
        }
    }
    out.push_back('>');
    return out;
}

constexpr auto self_closing_tag(std::string_view name, std::initializer_list<Node> children) -> std::string {
    size_t attrs_len = 0;
    size_t classes_len = 0;
    size_t class_count = 0;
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
        }
    }

    const size_t id_total = id_sv.empty() ? 0 : (6 + id_sv.size());
    const size_t cls_total = class_count == 0 ? 0 : (9 + classes_len + (class_count - 1));

    std::string out;
    out.reserve(1 + name.size() + id_total + cls_total + attrs_len + 2);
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
            const std::string_view sv(c.str);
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
    for (const auto& c : children) {
        const std::string_view sv(c.str);
        if (sv.starts_with(' ') && !(sv.size() > 1 && (sv[1] == '.' || sv[1] == '#'))) {
            out.append(sv);
        }
    }
    out.append("/>");
    return out;
}
} // namespace detail

// ── components ────────────────────────────────────────────────────────────────
template<fixed_string Tag>
struct elem : Node {
    constexpr elem(std::initializer_list<Node> c) : Node{raw_tag{}, detail::tag(Tag.value.data(), c)} {}

    template<typename... Args>
    constexpr elem(Args&&... args) : elem({Node(std::forward<Args>(args))...}) {}
};

template<fixed_string Tag>
struct void_elem : Node {
    constexpr void_elem(std::initializer_list<Node> c = {}) : Node{raw_tag{}, detail::void_tag(Tag.value.data(), c)} {}

    template<typename... Args>
    constexpr void_elem(Args&&... args) : void_elem({Node(std::forward<Args>(args))...}) {}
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
        return add(std::format("--{}", name), num(v, decimals) + std::string(unit));
    }
    auto var(std::string_view name, std::string_view v) -> inline_style& {
        return add(std::format("--{}", name), std::string(v));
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
    std::string result;
    const auto add = [&result](std::string_view s) -> auto {
        if (!s.empty()) {
            if (!result.empty()) {
                result += ' ';
            }
            result += sanitize::html_escape(s);
        }
    };
    // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-array-to-pointer-decay,hicpp-no-array-decay)
    (add(std::forward<Args>(args)), ...);
    if (result.empty()) {
        return {};
    }
    return raw(std::format(" .{}", result));
}

} // namespace html
