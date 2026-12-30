#pragma once
#include "html.hpp"

namespace svg {

template<typename T>
concept numeric_int = std::integral<T> && !std::is_same_v<T, bool> && !std::is_same_v<T, char> &&
                      !std::is_same_v<T, signed char> && !std::is_same_v<T, unsigned char>;

// SVG has no void elements: "<path d=...>" without "/>" stays open, and whatever
// follows it nests inside. So leaves always self-close.
template<html::fixed_string Tag>
struct leaf : html::Node {
    static constexpr std::string_view kTagName{Tag.value.data(), Tag.value.size() - 1};

    constexpr leaf(std::initializer_list<html::Node> c = {})
        : html::Node{html::raw_tag{}, html::detail::self_closing_tag(kTagName, c)} {}

    template<typename... Args>
    // NOLINTBEGIN(*-explicit-constructor): implicit on purpose, the svg DSL builds nodes and attributes from plain
    // values
    constexpr leaf(Args&&... args) : html::Node{html::raw_tag{}, build_variadic(std::forward<Args>(args)...)} {}
    // NOLINTEND(*-explicit-constructor)

private:
    template<typename... Args>
    static constexpr auto build_variadic(Args&&... args) -> std::string {
        const std::array<html::detail::NodeView, sizeof...(Args)> views{
            html::detail::NodeView(std::forward<Args>(args))...};
        return html::detail::empty_tag_impl<true>(kTagName, views);
    }
};

// ── Attribute helpers ─────────────────────────────────────────────────────────
struct attr_t {
    constexpr auto operator()(std::string_view name, const html::attr_value& value) const -> html::Node {
        return html::attr(name, value);
    }

    // Presentation
    [[nodiscard]] constexpr auto fill(const html::attr_value& v) const {
        return html::attr.unchecked("fill", v.s);
    }
    [[nodiscard]] constexpr auto stroke(const html::attr_value& v) const {
        return html::attr.unchecked("stroke", v.s);
    }
    [[nodiscard]] constexpr auto stroke_width(const html::attr_value& v) const {
        return html::attr.unchecked("stroke-width", v.s);
    }
    [[nodiscard]] constexpr auto stroke_linecap(const html::attr_value& v) const {
        return html::attr.unchecked("stroke-linecap", v.s);
    }
    [[nodiscard]] constexpr auto stroke_linejoin(const html::attr_value& v) const {
        return html::attr.unchecked("stroke-linejoin", v.s);
    }
    [[nodiscard]] constexpr auto fill_rule(const html::attr_value& v) const {
        return html::attr.unchecked("fill-rule", v.s);
    }
    [[nodiscard]] constexpr auto opacity(const html::attr_value& v) const {
        return html::attr.unchecked("opacity", v.s);
    }

    // Dimensions & position
    [[nodiscard]] constexpr auto width(const html::attr_value& v) const {
        return html::attr.unchecked("width", v.s);
    }
    template<numeric_int T>
    [[nodiscard]] auto width(T v) const {
        return html::attr.unchecked_int("width", v);
    }
    [[nodiscard]] constexpr auto height(const html::attr_value& v) const {
        return html::attr.unchecked("height", v.s);
    }
    template<numeric_int T>
    [[nodiscard]] auto height(T v) const {
        return html::attr.unchecked_int("height", v);
    }
    [[nodiscard]] constexpr auto x(const html::attr_value& v) const {
        return html::attr.unchecked("x", v.s);
    }
    template<numeric_int T>
    [[nodiscard]] auto x(T v) const {
        return html::attr.unchecked_int("x", v);
    }
    [[nodiscard]] constexpr auto y(const html::attr_value& v) const {
        return html::attr.unchecked("y", v.s);
    }
    template<numeric_int T>
    [[nodiscard]] auto y(T v) const {
        return html::attr.unchecked_int("y", v);
    }
    [[nodiscard]] constexpr auto rx(const html::attr_value& v) const {
        return html::attr.unchecked("rx", v.s);
    }
    template<numeric_int T>
    [[nodiscard]] auto rx(T v) const {
        return html::attr.unchecked_int("rx", v);
    }
    [[nodiscard]] constexpr auto ry(const html::attr_value& v) const {
        return html::attr.unchecked("ry", v.s);
    }
    template<numeric_int T>
    [[nodiscard]] auto ry(T v) const {
        return html::attr.unchecked_int("ry", v);
    }
    [[nodiscard]] constexpr auto cx(const html::attr_value& v) const {
        return html::attr.unchecked("cx", v.s);
    }
    template<numeric_int T>
    [[nodiscard]] auto cx(T v) const {
        return html::attr.unchecked_int("cx", v);
    }
    [[nodiscard]] constexpr auto cy(const html::attr_value& v) const {
        return html::attr.unchecked("cy", v.s);
    }
    template<numeric_int T>
    [[nodiscard]] auto cy(T v) const {
        return html::attr.unchecked_int("cy", v);
    }
    [[nodiscard]] constexpr auto r(const html::attr_value& v) const {
        return html::attr.unchecked("r", v.s);
    }
    template<numeric_int T>
    [[nodiscard]] auto r(T v) const {
        return html::attr.unchecked_int("r", v);
    }
    [[nodiscard]] constexpr auto x1(const html::attr_value& v) const {
        return html::attr.unchecked("x1", v.s);
    }
    template<numeric_int T>
    [[nodiscard]] auto x1(T v) const {
        return html::attr.unchecked_int("x1", v);
    }
    [[nodiscard]] constexpr auto y1(const html::attr_value& v) const {
        return html::attr.unchecked("y1", v.s);
    }
    template<numeric_int T>
    [[nodiscard]] auto y1(T v) const {
        return html::attr.unchecked_int("y1", v);
    }
    [[nodiscard]] constexpr auto x2(const html::attr_value& v) const {
        return html::attr.unchecked("x2", v.s);
    }
    template<numeric_int T>
    [[nodiscard]] auto x2(T v) const {
        return html::attr.unchecked_int("x2", v);
    }
    [[nodiscard]] constexpr auto y2(const html::attr_value& v) const {
        return html::attr.unchecked("y2", v.s);
    }
    template<numeric_int T>
    [[nodiscard]] auto y2(T v) const {
        return html::attr.unchecked_int("y2", v);
    }

    // Path & shape data
    [[nodiscard]] constexpr auto d(const html::attr_value& v) const {
        return html::attr.unchecked("d", v.s);
    }
    [[nodiscard]] constexpr auto points(const html::attr_value& v) const {
        return html::attr.unchecked("points", v.s);
    }

    // Viewport & transform
    [[nodiscard]] constexpr auto viewBox(const html::attr_value& v) const {
        return html::attr.unchecked("viewBox", v.s);
    }
    [[nodiscard]] constexpr auto transform(const html::attr_value& v) const {
        return html::attr.unchecked("transform", v.s);
    }
    [[nodiscard]] constexpr auto preserveAspectRatio(const html::attr_value& v) const {
        return html::attr.unchecked("preserveAspectRatio", v.s);
    }

    // Gradient
    [[nodiscard]] constexpr auto offset(const html::attr_value& v) const {
        return html::attr.unchecked("offset", v.s);
    }
    [[nodiscard]] constexpr auto stop_color(const html::attr_value& v) const {
        return html::attr.unchecked("stop-color", v.s);
    }
    [[nodiscard]] constexpr auto stop_opacity(const html::attr_value& v) const {
        return html::attr.unchecked("stop-opacity", v.s);
    }
    [[nodiscard]] constexpr auto gradientUnits(const html::attr_value& v) const {
        return html::attr.unchecked("gradientUnits", v.s);
    }

    // General
    [[nodiscard]] constexpr auto id(const html::attr_value& v) const {
        return html::attr.unchecked("id", v.s);
    }
    [[nodiscard]] constexpr auto class_(const html::attr_value& v) const {
        return html::attr.unchecked("class", v.s);
    }
    [[nodiscard]] constexpr auto style(const html::attr_value& v) const {
        return html::attr.unchecked("style", v.s);
    }
    [[nodiscard]] auto href(const html::attr_value& v) const {
        return html::attr.unchecked("href", sanitize::safe_url_view(v.s));
    }
    [[nodiscard]] constexpr auto aria_label(const html::attr_value& v) const {
        return html::attr.unchecked("aria-label", v.s);
    }
    [[nodiscard]] constexpr auto xmlns(const html::attr_value& v) const {
        return html::attr.unchecked("xmlns", v.s);
    }
    [[nodiscard]] constexpr auto vector_effect(const html::attr_value& v) const {
        return html::attr.unchecked("vector-effect", v.s);
    }
    [[nodiscard]] constexpr auto stroke_dasharray(const html::attr_value& v) const {
        return html::attr.unchecked("stroke-dasharray", v.s);
    }
    [[nodiscard]] constexpr auto stroke_opacity(const html::attr_value& v) const {
        return html::attr.unchecked("stroke-opacity", v.s);
    }
    [[nodiscard]] constexpr auto fill_opacity(const html::attr_value& v) const {
        return html::attr.unchecked("fill-opacity", v.s);
    }
    [[nodiscard]] constexpr auto text_anchor(const html::attr_value& v) const {
        return html::attr.unchecked("text-anchor", v.s);
    }
    [[nodiscard]] constexpr auto role(const html::attr_value& v) const {
        return html::attr.unchecked("role", v.s);
    }
    // viewBox="0 0 w h"
    [[nodiscard]] auto viewbox(double w, double h) const {
        std::string s;
        s.reserve(24);
        s.append("0 0 ");
        html::append_num(s, w);
        s.push_back(' ');
        html::append_num(s, h);
        return html::attr.unchecked("viewBox", s);
    }
    [[nodiscard]] auto viewbox(double x, double y, double w, double h) const {
        std::string s;
        s.reserve(32);
        html::append_num(s, x);
        s.push_back(' ');
        html::append_num(s, y);
        s.push_back(' ');
        html::append_num(s, w);
        s.push_back(' ');
        html::append_num(s, h);
        return html::attr.unchecked("viewBox", s);
    }
};

inline constexpr attr_t attr;

// ── Path data ─────────────────────────────────────────────────────────────────
// path_data d; d.move(0, h).line(x, y).close(); svg::path{svg::attr.d(d), ...}
// Numbers are rounded to `decimals` places (default 1, enough for pixel coordinates).
class path_data {
public:
    explicit path_data(int decimals = 1) : decimals_(decimals) {}

    auto move(double x, double y) -> path_data& {
        return cmd('M', {x, y});
    }
    auto line(double x, double y) -> path_data& {
        return cmd('L', {x, y});
    }
    auto horizontal(double x) -> path_data& {
        return cmd('H', {x});
    }
    auto vertical(double y) -> path_data& {
        return cmd('V', {y});
    }
    auto curve(double x1, double y1, double x2, double y2, double x, double y) -> path_data& {
        return cmd('C', {x1, y1, x2, y2, x, y});
    }
    auto quad(double x1, double y1, double x, double y) -> path_data& {
        return cmd('Q', {x1, y1, x, y});
    }
    auto arc(double rx, double ry, double rotation, bool large, bool sweep, double x, double y) -> path_data& {
        return cmd('A', {rx, ry, rotation, large ? 1.0 : 0.0, sweep ? 1.0 : 0.0, x, y});
    }
    auto close() -> path_data& {
        d_ += 'Z';
        return *this;
    }
    // Moves to the first point, then lines through the rest. Empty input adds nothing.
    template<std::ranges::range Points>
    auto polyline(const Points& pts) -> path_data& {
        if constexpr (std::ranges::sized_range<Points>) {
            d_.reserve(d_.size() + (std::ranges::size(pts) * 14));
        }
        bool first = true;
        for (const auto& [x, y] : pts) {
            first ? move(x, y) : line(x, y);
            first = false;
        }
        return *this;
    }
    [[nodiscard]] auto empty() const -> bool {
        return d_.empty();
    }
    [[nodiscard]] auto str() const -> const std::string& {
        return d_;
    }
    // NOLINTBEGIN(*-explicit-constructor): implicit on purpose, the svg DSL builds nodes and attributes from plain
    // values
    operator html::attr_value() const {
        // NOLINTEND(*-explicit-constructor)
        return html::attr_value{d_};
    }

private:
    auto cmd(char c, std::initializer_list<double> args) -> path_data& {
        d_ += c;
        bool first = true;
        for (const double a : args) {
            if (!first) {
                d_ += ',';
            }
            html::append_num(d_, a, decimals_);
            first = false;
        }
        return *this;
    }
    std::string d_;
    int decimals_;
};

// "x1,y1 x2,y2 ..." for polyline/polygon points.
template<std::ranges::range Points>
auto points(const Points& pts, int decimals = 1) -> std::string {
    std::string out;
    if constexpr (std::ranges::sized_range<Points>) {
        out.reserve(std::ranges::size(pts) * 14);
    }
    for (const auto& [x, y] : pts) {
        if (!out.empty()) {
            out += ' ';
        }
        html::append_num(out, x, decimals);
        out += ',';
        html::append_num(out, y, decimals);
    }
    return out;
}

// ── Container elements (paired open/close tags) ───────────────────────────────
using svg = html::elem<"svg">;
using g = html::elem<"g">;
using defs = html::elem<"defs">;
using symbol_el = html::elem<"symbol">;
using text = html::elem<"text">;
using tspan = html::elem<"tspan">;
using clipPath = html::elem<"clipPath">;
using mask = html::elem<"mask">;
using marker = html::elem<"marker">;
using pattern = html::elem<"pattern">;
using linearGradient = html::elem<"linearGradient">;
using radialGradient = html::elem<"radialGradient">;
using stop = html::elem<"stop">;
using title = html::elem<"title">;

// ── Leaf elements (no children) ───────────────────────────────────────────────
using path = leaf<"path">;
using circle = leaf<"circle">;
using ellipse = leaf<"ellipse">;
using rect = leaf<"rect">;
using line = leaf<"line">;
using polyline = leaf<"polyline">;
using polygon = leaf<"polygon">;
using use_el = leaf<"use">;
using image = leaf<"image">;

} // namespace svg
