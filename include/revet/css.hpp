#pragma once

#include "html.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <format>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace html {

struct css_props {
    std::string_view display, position, top, right, bottom, left;
    std::string_view width, height, min_width, min_height, max_width, max_height;
    std::string_view margin, margin_top, margin_right, margin_bottom, margin_left;
    std::string_view padding, padding_top, padding_right, padding_bottom, padding_left;
    std::string_view box_sizing, overflow, overflow_x, overflow_y;
    std::string_view flex, flex_direction, flex_wrap, flex_flow;
    std::string_view flex_grow, flex_shrink, flex_basis;
    std::string_view grid, grid_template, grid_template_columns, grid_template_rows;
    std::string_view grid_gap, grid_column, grid_row, grid_area;
    std::string_view justify_content, justify_items, justify_self;
    std::string_view align_content, align_items, align_self;
    std::string_view gap, row_gap, column_gap;
    std::string_view border, border_width, border_style, border_color, border_radius;
    std::string_view background, background_color, background_image, background_size, background_position;
    std::string_view color, font_family, font_size, font_weight, line_height, text_align, text_decoration;
    std::string_view opacity, visibility, cursor, z_index, pointer_events;
    std::string_view transition, transform, animation;
    std::string_view list_style, list_style_type, list_style_position;
    std::string_view table_layout, border_collapse, border_spacing;
    std::string_view content, counter_increment, counter_reset;
    std::string_view will_change, contain;
    std::string_view aspect_ratio, content_visibility, container_type, container_name;
    std::string_view text_wrap, color_scheme, accent_color;
    std::string_view outline, outline_offset, scroll_margin_top, overscroll_behavior;
    std::string_view inset, place_items;
    std::string_view anchor_name, position_anchor, position_area, position_try_fallbacks;
    std::string_view interpolate_size, transition_behavior;

    [[nodiscard]] auto to_string() const -> std::string {
        // NOLINTBEGIN(cppcoreguidelines-pro-bounds-pointer-arithmetic)
        std::array<char, 1024> stack_buf{};
        char* dst = stack_buf.data();
        char* const stack_end = stack_buf.data() + stack_buf.size();
        std::string heap_out;
        bool spilled = false;
        const auto emit = [&](std::string_view prop, std::string_view val) -> void {
            if (val.empty()) {
                return;
            }
            const std::size_t need = prop.size() + val.size() + 2;
            if (!spilled && static_cast<std::size_t>(stack_end - dst) >= need) {
                std::memcpy(dst, prop.data(), prop.size());
                dst += prop.size();
                *dst++ = ':';
                std::memcpy(dst, val.data(), val.size());
                dst += val.size();
                *dst++ = ';';
                return;
            }
            if (!spilled) {
                heap_out.reserve(static_cast<std::size_t>(dst - stack_buf.data()) + need + 256);
                heap_out.append(stack_buf.data(), static_cast<std::size_t>(dst - stack_buf.data()));
                spilled = true;
            }
            heap_out.append(prop);
            heap_out.push_back(':');
            heap_out.append(val);
            heap_out.push_back(';');
        };
        emit("display", display);
        emit("position", position);
        emit("top", top);
        emit("right", right);
        emit("bottom", bottom);
        emit("left", left);
        emit("width", width);
        emit("height", height);
        emit("min-width", min_width);
        emit("min-height", min_height);
        emit("max-width", max_width);
        emit("max-height", max_height);
        emit("margin", margin);
        emit("margin-top", margin_top);
        emit("margin-right", margin_right);
        emit("margin-bottom", margin_bottom);
        emit("margin-left", margin_left);
        emit("padding", padding);
        emit("padding-top", padding_top);
        emit("padding-right", padding_right);
        emit("padding-bottom", padding_bottom);
        emit("padding-left", padding_left);
        emit("box-sizing", box_sizing);
        emit("overflow", overflow);
        emit("overflow-x", overflow_x);
        emit("overflow-y", overflow_y);
        emit("flex", flex);
        emit("flex-direction", flex_direction);
        emit("flex-wrap", flex_wrap);
        emit("flex-flow", flex_flow);
        emit("flex-grow", flex_grow);
        emit("flex-shrink", flex_shrink);
        emit("flex-basis", flex_basis);
        emit("grid", grid);
        emit("grid-template", grid_template);
        emit("grid-template-columns", grid_template_columns);
        emit("grid-template-rows", grid_template_rows);
        emit("grid-gap", grid_gap);
        emit("grid-column", grid_column);
        emit("grid-row", grid_row);
        emit("grid-area", grid_area);
        emit("justify-content", justify_content);
        emit("justify-items", justify_items);
        emit("justify-self", justify_self);
        emit("align-content", align_content);
        emit("align-items", align_items);
        emit("align-self", align_self);
        emit("gap", gap);
        emit("row-gap", row_gap);
        emit("column-gap", column_gap);
        emit("border", border);
        emit("border-width", border_width);
        emit("border-style", border_style);
        emit("border-color", border_color);
        emit("border-radius", border_radius);
        emit("background", background);
        emit("background-color", background_color);
        emit("background-image", background_image);
        emit("background-size", background_size);
        emit("background-position", background_position);
        emit("color", color);
        emit("font-family", font_family);
        emit("font-size", font_size);
        emit("font-weight", font_weight);
        emit("line-height", line_height);
        emit("text-align", text_align);
        emit("text-decoration", text_decoration);
        emit("opacity", opacity);
        emit("visibility", visibility);
        emit("cursor", cursor);
        emit("z-index", z_index);
        emit("pointer-events", pointer_events);
        emit("transition", transition);
        emit("transform", transform);
        emit("animation", animation);
        emit("list-style", list_style);
        emit("list-style-type", list_style_type);
        emit("list-style-position", list_style_position);
        emit("table-layout", table_layout);
        emit("border-collapse", border_collapse);
        emit("border-spacing", border_spacing);
        emit("content", content);
        emit("counter-increment", counter_increment);
        emit("counter-reset", counter_reset);
        emit("will-change", will_change);
        emit("contain", contain);
        emit("aspect-ratio", aspect_ratio);
        emit("content-visibility", content_visibility);
        emit("container-type", container_type);
        emit("container-name", container_name);
        emit("text-wrap", text_wrap);
        emit("color-scheme", color_scheme);
        emit("accent-color", accent_color);
        emit("outline", outline);
        emit("outline-offset", outline_offset);
        emit("scroll-margin-top", scroll_margin_top);
        emit("overscroll-behavior", overscroll_behavior);
        emit("inset", inset);
        emit("place-items", place_items);
        emit("anchor-name", anchor_name);
        emit("position-anchor", position_anchor);
        emit("position-area", position_area);
        emit("position-try-fallbacks", position_try_fallbacks);
        emit("interpolate-size", interpolate_size);
        emit("transition-behavior", transition_behavior);
        if (spilled) {
            return heap_out;
        }
        return {stack_buf.data(), static_cast<std::size_t>(dst - stack_buf.data())};
        // NOLINTEND(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    }
};

namespace detail {
// Accumulates per-request dynamic classes. Thread-local so concurrent requests
// don't mix class registrations. Flushed into <style> by html_doc::render().
inline auto style_registry() -> std::unordered_map<std::string, std::string>& {
    thread_local std::unordered_map<std::string, std::string> registry;
    return registry;
}

// ui:: component CSS/JS — keyed by component name, value is static string_view.
// Thread-local but idempotent: same key always has the same value.
inline auto ui_css_registry() -> std::unordered_map<std::string_view, std::string_view>& {
    thread_local std::unordered_map<std::string_view, std::string_view> registry;
    return registry;
}
inline auto ui_js_registry() -> std::unordered_map<std::string_view, std::string_view>& {
    thread_local std::unordered_map<std::string_view, std::string_view> registry;
    return registry;
}

// Pre-built CSS injected before dynamic classes (populated by the generated styles.hpp).
// Not thread-local — written once at startup and read-only thereafter.
inline auto all_css_block() -> std::string& {
    static std::string block;
    return block;
}

inline auto static_css_url() -> std::string& {
    static std::string url;
    return url;
}

inline auto external_css_enabled() -> bool& {
    static bool enabled = false;
    return enabled;
}

inline auto all_css_escaped() -> std::string& {
    static std::string esc;
    return esc;
}

inline auto all_css_escaped_src() -> std::string& {
    static std::string src;
    return src;
}

inline void set_static_css(std::string_view css, std::string_view url = {}) {
    std::string escaped = css.empty() ? std::string{} : escape_closing_tag(css, "style");
    std::string src(css);
    std::string url_str(url);
    all_css_escaped() = std::move(escaped);
    all_css_block() = src;
    all_css_escaped_src() = std::move(src);
    static_css_url() = std::move(url_str);
}

inline auto make_class_token(std::string_view name) -> std::string {
    std::string s;
    s.reserve(2 + name.size());
    s.append(" .");
    s.append(name);
    return s;
}

constexpr auto fnv1a(std::string_view s) -> uint32_t {
    return std::ranges::fold_left(
        s, 2166136261U, [](uint32_t h, char c) -> uint32_t { return (h ^ static_cast<uint8_t>(c)) * 16777619U; });
}

inline auto make_class_name(std::string_view rules) -> std::string {
    constexpr std::string_view kHex = "0123456789abcdef";
    const uint32_t h = fnv1a(rules);
    std::string out(11, '\0');
    out[0] = 'c';
    out[1] = 'w';
    out[2] = '-';
    for (int i = 0; i < 8; ++i) {
        out[3 + static_cast<size_t>(i)] = kHex[(h >> (28U - static_cast<unsigned>(i * 4))) & 0xFU];
    }
    return out;
}
} // namespace detail

struct css_class {
    std::string rules;
    std::string name;
    std::vector<std::pair<std::string, std::string>> pseudo;

    explicit css_class(std::string_view raw) : rules(raw), name(detail::make_class_name(raw)) {}
    explicit css_class(const css_props& p) : rules(p.to_string()), name(detail::make_class_name(rules)) {}

    [[nodiscard]] auto hover(const css_props& p) const -> css_class {
        return _pseudo(":hover", p.to_string());
    }
    [[nodiscard]] auto focus(const css_props& p) const -> css_class {
        return _pseudo(":focus", p.to_string());
    }
    [[nodiscard]] auto focus_visible(const css_props& p) const -> css_class {
        return _pseudo(":focus-visible", p.to_string());
    }
    [[nodiscard]] auto active(const css_props& p) const -> css_class {
        return _pseudo(":active", p.to_string());
    }
    [[nodiscard]] auto pseudo_sel(std::string_view sel, std::string_view raw) const -> css_class {
        return _pseudo(std::string(sel), std::string(raw));
    }
    [[nodiscard]] auto extra(std::string_view raw) const -> css_class {
        css_class c = *this;
        c.rules += raw;
        c.name = c._name();
        return c;
    }

    // NOLINTBEGIN(*-explicit-constructor): implicit on purpose, classes are passed directly as html nodes
    operator Node() const {
        detail::style_registry().try_emplace(name, rules);
        for (const auto& [sel, r] : pseudo) {
            detail::style_registry().try_emplace(name + sel, r);
        }
        return Node{raw_tag{}, detail::make_class_token(name)};
    }

private:
    [[nodiscard]] auto _pseudo(std::string sel, std::string r) const -> css_class {
        css_class c = *this;
        c.pseudo.emplace_back(std::move(sel), std::move(r));
        c.name = c._name();
        return c;
    }

    // The name must also cover the pseudo rules, else classes differing only in a hover rule share
    // one name and one hover rule.
    [[nodiscard]] auto _name() const -> std::string {
        if (pseudo.empty()) {
            return detail::make_class_name(rules);
        }
        std::string seed = rules;
        for (const auto& [sel, r] : pseudo) {
            seed += '\x1f';
            seed += sel;
            seed += '\x1f';
            seed += r;
        }
        return detail::make_class_name(seed);
    }
};

// Represents a static CSS class defined in styles/*.css.
// Supports .extra() to append dynamic inline rules to a derived class.
struct named_class {
    std::string_view css_name;

    [[nodiscard]] auto extra(std::string_view rules) const -> Node {
        std::string dyn_name = detail::make_class_name(rules);
        detail::style_registry().try_emplace(dyn_name, std::string(rules));
        // " .sec-label cw-abc123" → split() strips " ." prefix → "sec-label cw-abc123" → class="sec-label cw-abc123"
        std::string tok;
        tok.reserve(3 + css_name.size() + dyn_name.size());
        tok.append(" .");
        tok.append(css_name);
        tok.push_back(' ');
        tok.append(dyn_name);
        return Node{raw_tag{}, std::move(tok)};
    }

    operator Node() const {
        // NOLINTEND(*-explicit-constructor)
        return Node{raw_tag{}, detail::make_class_token(css_name)};
    }
};

// Sentinel placed in the HTML tree to mark where the <style> block is injected.
// html_doc::render() replaces it with the collected CSS; if absent, falls back
// to prepending into <head> (or the document root).
static constexpr std::string_view STYLES_SENTINEL = "<!--__REVET_STYLES__-->";

inline auto collect_styles() -> Node {
    return Node{raw_tag{}, std::string(STYLES_SENTINEL)};
}

// html::html_doc{html::lang("en"), html::head{...}, html::body{...}} gives <html lang="en">.
static constexpr std::string_view LANG_MARKER = "\x01revet-lang:";
inline auto lang(std::string_view language) -> Node {
    return Node{raw_tag{}, std::string(LANG_MARKER) + std::string(language)};
}

struct html_doc : Node {
    std::string inner;
    std::string lang;

    html_doc(std::initializer_list<Node> c) : Node{raw_tag{}, ""} {
        std::size_t inner_len = 0;
        for (const auto& n : c) {
            if (!n.str.starts_with(LANG_MARKER)) {
                inner_len += n.str.size();
            }
        }
        inner.reserve(inner_len);
        for (const auto& n : c) {
            if (n.str.starts_with(LANG_MARKER)) {
                lang = n.str.substr(LANG_MARKER.size());
                continue;
            }
            inner += n.str;
        }
        str = render();
        inner.clear();
        inner.shrink_to_fit();
    }

    [[nodiscard]] auto render() const -> std::string {
        if (inner.empty() && !str.empty()) {
            return str;
        }
        struct RegistryGuard {
            RegistryGuard() = default;
            RegistryGuard(const RegistryGuard&) = delete;
            auto operator=(const RegistryGuard&) -> RegistryGuard& = delete;
            RegistryGuard(RegistryGuard&&) = delete;
            auto operator=(RegistryGuard&&) -> RegistryGuard& = delete;
            ~RegistryGuard() {
                detail::style_registry().clear();
                detail::ui_css_registry().clear();
                detail::ui_js_registry().clear();
            }
        };
        const RegistryGuard guard;

        const bool use_external =
            detail::external_css_enabled() && !detail::static_css_url().empty() && !detail::all_css_block().empty();

        std::string dyn_css;
        if (!detail::ui_css_registry().empty() || !detail::style_registry().empty()) {
            dyn_css.reserve((detail::ui_css_registry().size() * 100) + (detail::style_registry().size() * 150));
            for (const auto& [k, rules] : detail::ui_css_registry()) {
                dyn_css += rules;
            }
            for (const auto& [name, rules] : detail::style_registry()) {
                dyn_css += '.';
                dyn_css += name;
                dyn_css += '{';
                dyn_css += rules;
                dyn_css += '}';
            }
        }

        std::string css;
        if (use_external) {
            css.reserve(40 + detail::static_css_url().size() + (dyn_css.empty() ? 0 : dyn_css.size() + 16));
            css.append("<link rel=\"stylesheet\" href=\"");
            sanitize::append_html_escaped(css, detail::static_css_url());
            css.append("\">");
            if (!dyn_css.empty()) {
                css.append("<style>");
                css.append(detail::escape_closing_tag(dyn_css, "style"));
                css.append("</style>");
            }
        } else {
            // Fast lock-free path when set via set_static_css(); fallback mutex cache if all_css_block() was mutated directly.
            std::string_view static_esc_sv;
            std::string static_esc_owned;
            if (!detail::all_css_block().empty()) {
                if (detail::all_css_block() == detail::all_css_escaped_src()) {
                    static_esc_sv = detail::all_css_escaped();
                } else {
                    static std::mutex esc_mu;
                    static std::string cached_src;
                    static std::string cached_esc;
                    const std::scoped_lock lk(esc_mu);
                    if (cached_src != detail::all_css_block()) {
                        cached_src = detail::all_css_block();
                        cached_esc = detail::escape_closing_tag(cached_src, "style");
                    }
                    static_esc_owned = cached_esc;
                    static_esc_sv = static_esc_owned;
                }
            }
            css.reserve(15 + static_esc_sv.size() + dyn_css.size());
            css.append("<style>");
            css.append(static_esc_sv);
            if (!dyn_css.empty()) {
                css.append(detail::escape_closing_tag(dyn_css, "style"));
            }
            css.append("</style>");
        }

        const std::string_view inner_sv(inner);
        const auto sentinel_pos = inner_sv.find(STYLES_SENTINEL);
        size_t head_insert = std::string_view::npos;
        if (sentinel_pos == std::string_view::npos) {
            for (size_t search = 0; (search = inner_sv.find("<head", search)) != std::string_view::npos; search += 5) {
                if (search + 5 < inner_sv.size()) {
                    const char next = inner_sv[search + 5];
                    if (next == '>' || next == ' ' || next == '\t' || next == '\n' || next == '\r') {
                        const size_t gt = inner_sv.find('>', search + 5);
                        if (gt != std::string_view::npos) {
                            head_insert = gt + 1;
                        }
                        break;
                    }
                }
            }
        }

        std::string out;
        out.reserve(32 + lang.size() + inner.size() + css.size());
        if (lang.empty()) {
            out.append("<!DOCTYPE html><html>");
        } else {
            out.append("<!DOCTYPE html><html lang=\"");
            sanitize::append_html_escaped(out, lang);
            out.append("\">");
        }

        if (sentinel_pos != std::string_view::npos) {
            out.append(inner_sv.substr(0, sentinel_pos));
            out.append(css);
            out.append(inner_sv.substr(sentinel_pos + STYLES_SENTINEL.size()));
            out.append("</html>");
        } else if (head_insert != std::string_view::npos) {
            out.append(inner_sv.substr(0, head_insert));
            out.append(css);
            out.append(inner_sv.substr(head_insert));
            out.append("</html>");
        } else {
            out.append(css);
            out.append(inner_sv);
            out.append("</html>");
        }

        if (!detail::ui_js_registry().empty()) {
            std::string js;
            for (const auto& [k, snippet] : detail::ui_js_registry()) {
                js += snippet;
            }
            if (!js.empty()) {
                const auto& nonce = detail::csp_nonce();
                std::string script;
                script.reserve(32 + nonce.size() + js.size());
                if (nonce.empty()) {
                    script.append("<script>");
                } else {
                    script.append("<script nonce=\"");
                    sanitize::append_html_escaped(script, nonce);
                    script.append("\">");
                }
                script.append(detail::escape_closing_tag(js, "script"));
                script.append("</script>");
                const auto body = out.rfind("</body>");
                if (body != std::string::npos) {
                    out.insert(body, script);
                } else {
                    out += script;
                }
            }
        }
        return out;
    }
};

} // namespace html
