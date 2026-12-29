#pragma once

#include "html.hpp"
#include "web.hpp"

#include <chrono>
#include <string_view>
#include <type_traits>

namespace htmx {

// ── HTML DSL Attribute Helpers ────────────────────────────────────────────
// All delegate to html::attr() for consistent escaping and leading-space protocol

namespace attr {
// HTTP method targets
inline auto get(std::string_view url) -> html::Node {
    return html::attr("hx-get", url);
}
inline auto post(std::string_view url) -> html::Node {
    return html::attr("hx-post", url);
}
inline auto put(std::string_view url) -> html::Node {
    return html::attr("hx-put", url);
}
inline auto del(std::string_view url) -> html::Node {
    return html::attr("hx-delete", url);
}
inline auto patch(std::string_view url) -> html::Node {
    return html::attr("hx-patch", url);
}

// Swap targets and strategies
inline auto target(std::string_view sel) -> html::Node {
    return html::attr("hx-target", sel);
}
inline auto target(const html::id& id) -> html::Node {
    return html::attr("hx-target", id.selector());
}
template<typename T>
inline auto target(const html::typed_id<T>& id) -> html::Node {
    return html::attr("hx-target", id.selector());
}
// NOLINTNEXTLINE(bugprone-exception-escape): named for hx-swap, not a swap function
inline auto swap(std::string_view strategy) -> html::Node {
    return html::attr("hx-swap", strategy);
}
inline auto swap_outer_html() -> html::Node {
    return swap("outerHTML");
}
inline auto swap_inner_html() -> html::Node {
    return swap("innerHTML");
}
// Enables Same-Document View Transitions on htmx swaps (Baseline Newly Available).
inline auto swap_transition(std::string_view strategy = "innerHTML") -> html::Node {
    return swap(std::string(strategy) + " transition:true");
}
inline auto swap_before_begin() -> html::Node {
    return swap("beforebegin");
}
inline auto swap_after_begin() -> html::Node {
    return swap("afterbegin");
}
inline auto swap_before_end() -> html::Node {
    return swap("beforeend");
}
inline auto swap_after_end() -> html::Node {
    return swap("afterend");
}
inline auto swap_delete() -> html::Node {
    return swap("delete");
}
inline auto select(std::string_view sel) -> html::Node {
    return html::attr("hx-select", sel);
}
inline auto select(const html::id& id) -> html::Node {
    return html::attr("hx-select", id.selector());
}

// Event triggers
inline auto trigger(std::string_view event) -> html::Node {
    return html::attr("hx-trigger", event);
}
// trigger_input: fires on input+change, with optional debounce delay
inline auto trigger_input(std::chrono::milliseconds debounce = {}) -> html::Node {
    if (debounce.count() == 0) {
        return trigger("input changed");
    }
    return trigger(std::format("input changed delay:{}ms", debounce.count()));
}
inline auto confirm(std::string_view message) -> html::Node {
    return html::attr("hx-confirm", message);
}

// History management
inline auto push_url(std::string_view url) -> html::Node {
    return html::attr("hx-push-url", url);
}
inline auto replace_url(std::string_view url) -> html::Node {
    return html::attr("hx-replace-url", url);
}

// Misc
inline auto boost() -> html::Node {
    return html::attr("hx-boost", "true");
}
// Boosted navigation that swaps only the target region (e.g. `#page`) instead of rebuilding `<body>`.
inline auto boost_target(std::string_view sel) -> html::Node {
    return html::Node(html::raw_tag{}, boost().str + target(sel).str + select(sel).str + swap_outer_html().str);
}
inline auto boost_target(const html::id& id) -> html::Node {
    return boost_target(id.selector());
}
// Starts an htmx GET on mousedown (~60-120 ms before click) with zero wasted hover requests.
inline auto trigger_mousedown() -> html::Node {
    return trigger("mousedown");
}
inline auto vals(std::string_view json) -> html::Node {
    return html::attr("hx-vals", json);
}
inline auto include(std::string_view sel) -> html::Node {
    return html::attr("hx-include", sel);
}
inline auto indicator(std::string_view sel) -> html::Node {
    return html::attr("hx-indicator", sel);
}
inline auto swap_oob(std::string_view strategy = "true") -> html::Node {
    return html::attr("hx-swap-oob", strategy);
}
inline auto params(std::string_view p) -> html::Node {
    return html::attr("hx-params", p);
}
inline auto sync(std::string_view s) -> html::Node {
    return html::attr("hx-sync", s);
}
inline auto ext(std::string_view e) -> html::Node {
    return html::attr("hx-ext", e);
}
inline auto headers(std::string_view h) -> html::Node {
    return html::attr("hx-headers", h);
}
inline auto disinherit(std::string_view d) -> html::Node {
    return html::attr("hx-disinherit", d);
}
inline auto encoding(std::string_view e) -> html::Node {
    return html::attr("hx-encoding", e);
}
inline auto on(std::string_view event, std::string_view code) -> html::Node {
    if (!html::detail::is_valid_attr_name(event)) {
        return {};
    }
    return html::attr(std::format("hx-on:{}", event), code);
}
inline auto validate() -> html::Node {
    return html::attr("hx-validate", "true");
}

// History & preservation
inline auto preserve() -> html::Node {
    return html::attr("hx-preserve", "true");
}
inline auto history(std::string_view v) -> html::Node {
    return html::attr("hx-history", v);
}
inline auto history_elt() -> html::Node {
    return html::attr("hx-history-elt", "true");
}

// Element state
inline auto disabled_elt(std::string_view sel) -> html::Node {
    return html::attr("hx-disabled-elt", sel);
}
inline auto select_oob(std::string_view sel) -> html::Node {
    return html::attr("hx-select-oob", sel);
}
} // namespace attr

// ── Optimistic Updates ────────────────────────────────────────────────────
// Fires before the HTMX request; server fragment confirms or corrects on swap.
//
// Three overloads:
//   optimistic(typed_id<T>, delta)    — shorthand for integral increment/decrement
//   optimistic(typed_id<T>, op)       — any JsMappable op (built-in or user-defined)
//   optimistic(id,          js)       — untyped fallback: raw JS with `e` pre-bound
//
// JsMappable concept — implement to_js(element_id) to create custom operations:
//
//   struct ClampAdd {
//       int amount, max;
//       auto to_js(std::string_view id) const -> std::string {
//           return std::format(
//               "let e=document.getElementById('{}'),v=parseInt(e.textContent,10);"
//               "e.textContent=Math.min(v+{},{})", id, amount, max);
//       }
//   };
//   htmx::optimistic(k_count, ClampAdd{.amount=1, .max=100})

template<typename Op>
concept JsMappable = requires(const Op& op, std::string_view id) {
    { op.to_js(id) } -> std::convertible_to<std::string>;
};

// JsRollbackable — extends JsMappable with a rollback_js(id) method.
// Built-in ops implement both; user-defined ops may implement either.
// When present, optimistic() automatically emits hx-on:htmx:send-error.
template<typename Op>
concept JsRollbackable = JsMappable<Op> && requires(const Op& op, std::string_view id) {
    { op.rollback_js(id) } -> std::convertible_to<std::string>;
};

namespace detail {
inline auto js_escape(std::string_view s) -> std::string {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        const auto c = static_cast<unsigned char>(s.at(i));
        if (c == '\\') {
            out += "\\\\";
        } else if (c == '\'') {
            out += "\\'";
        } else if (c == '"') {
            out += "\\\"";
        } else if (c == '\n') {
            out += "\\n";
        } else if (c == '\r') {
            out += "\\r";
        } else if (c == '<') {
            out += "\\u003c";
        } else if (c == '>') {
            out += "\\u003e";
        } else if (c == '\0') {
            out += "\\u0000";
        } else if (c == 0xE2U && i + 2 < s.size() && static_cast<unsigned char>(s.at(i + 1)) == 0x80U &&
                   (static_cast<unsigned char>(s.at(i + 2)) == 0xA8U ||
                    static_cast<unsigned char>(s.at(i + 2)) == 0xA9U)) {
            out += (static_cast<unsigned char>(s.at(i + 2)) == 0xA8U) ? "\\u2028" : "\\u2029";
            i += 2;
        } else {
            out += static_cast<char>(c);
        }
    }
    return out;
}
} // namespace detail

// ── Built-in JsMappable operations (htmx::js::*) ─────────────────────────

namespace js {
template<typename T = int>
    requires std::integral<T> || std::floating_point<T>
struct increment {
    T by = 1;
    [[nodiscard]] auto to_js(std::string_view id) const -> std::string {
        const auto esc_id = detail::js_escape(id);
        if constexpr (std::floating_point<T>) {
            const double safe = std::isfinite(static_cast<double>(by)) ? static_cast<double>(by) : 0.0;
            return std::format("revet.opt.incrFloat('{}',{})", esc_id, safe);
        } else {
            return std::format("revet.opt.incrInt('{}',{})", esc_id, by);
        }
    }
    [[nodiscard]] auto rollback_js(std::string_view id) const -> std::string {
        return std::format("revet.opt.restoreText('{}')", detail::js_escape(id));
    }
};

template<typename T = int>
    requires std::integral<T> || std::floating_point<T>
struct decrement {
    T by = 1;
    [[nodiscard]] auto to_js(std::string_view id) const -> std::string {
        const auto esc_id = detail::js_escape(id);
        if constexpr (std::floating_point<T>) {
            const double safe = std::isfinite(static_cast<double>(by)) ? static_cast<double>(by) : 0.0;
            return std::format("revet.opt.decrFloat('{}',{})", esc_id, safe);
        } else {
            return std::format("revet.opt.decrInt('{}',{})", esc_id, by);
        }
    }
    [[nodiscard]] auto rollback_js(std::string_view id) const -> std::string {
        return std::format("revet.opt.restoreText('{}')", detail::js_escape(id));
    }
};

struct set_text {
    std::string_view value;
    [[nodiscard]] auto to_js(std::string_view id) const -> std::string {
        return std::format("revet.opt.setText('{}','{}')", detail::js_escape(id), detail::js_escape(value));
    }
    [[nodiscard]] auto rollback_js(std::string_view id) const -> std::string {
        return std::format("revet.opt.restoreText('{}')", detail::js_escape(id));
    }
};

struct toggle_class {
    std::string_view cls;
    [[nodiscard]] auto to_js(std::string_view id) const -> std::string {
        return std::format("revet.opt.toggleClass('{}','{}')", detail::js_escape(id), detail::js_escape(cls));
    }
    [[nodiscard]] auto rollback_js(std::string_view id) const -> std::string {
        return std::format("revet.opt.rollbackClass('{}','{}')", detail::js_escape(id), detail::js_escape(cls));
    }
};

struct add_class {
    std::string_view cls;
    [[nodiscard]] auto to_js(std::string_view id) const -> std::string {
        return std::format("revet.opt.addClass('{}','{}')", detail::js_escape(id), detail::js_escape(cls));
    }
    [[nodiscard]] auto rollback_js(std::string_view id) const -> std::string {
        return std::format("revet.opt.removeClass('{}','{}')", detail::js_escape(id), detail::js_escape(cls));
    }
};

struct remove_class {
    std::string_view cls;
    [[nodiscard]] auto to_js(std::string_view id) const -> std::string {
        return std::format("revet.opt.removeClass('{}','{}')", detail::js_escape(id), detail::js_escape(cls));
    }
    [[nodiscard]] auto rollback_js(std::string_view id) const -> std::string {
        return std::format("revet.opt.addClass('{}','{}')", detail::js_escape(id), detail::js_escape(cls));
    }
};
} // namespace js

// ── optimistic() overloads ────────────────────────────────────────────────

// JsMappable op: optimistic(k_count, htmx::js::increment{.by=5})
//                optimistic(k_count, ClampAdd{.amount=1, .max=100})
// Emits hx-on:htmx:send-error rollback automatically if Op is JsRollbackable.
template<typename T, JsMappable Op>
inline auto optimistic(const html::typed_id<T>& id, const Op& op) -> html::Node {
    if constexpr (JsRollbackable<Op>) {
        return html::fragment(attr::on("htmx:before-request", op.to_js(id.name)),
                              attr::on("htmx:send-error", op.rollback_js(id.name)));
    } else {
        return attr::on("htmx:before-request", op.to_js(id.name));
    }
}

// Shorthand delta: optimistic(k_count, +1) / optimistic(k_price, +0.5)
template<typename T>
    requires std::integral<T> || std::floating_point<T>
inline auto optimistic(const html::typed_id<T>& id, T delta) -> html::Node {
    if (delta >= T{0}) {
        return optimistic(id, js::increment<T>{delta});
    }
    if constexpr (std::signed_integral<T>) {
        using U = std::make_unsigned_t<T>;
        const auto mag = static_cast<U>(static_cast<U>(0) - static_cast<U>(delta));
        return optimistic(id, js::decrement<U>{mag});
    } else {
        return optimistic(id, js::decrement<T>{-delta});
    }
}

// Bool shorthand: toggles a CSS class; rolls back on network error.
inline auto optimistic(const html::typed_id<bool>& id) -> html::Node {
    const js::toggle_class op{.cls = id.cls};
    return html::fragment(attr::on("htmx:before-request", op.to_js(id.name)),
                          attr::on("htmx:send-error", op.rollback_js(id.name)));
}

// Untyped fallback: raw JS with `e` pre-bound to the element. No auto-rollback.
//   optimistic(k_btn, "e.classList.toggle('active')")
inline auto optimistic(const html::id& id, std::string_view js) -> html::Node {
    return attr::on("htmx:before-request",
                    std::format("let e=document.getElementById('{}');{}", detail::js_escape(id.name), js));
}

// ── Container optimistic updates ──────────────────────────────────────────
// Inject HTML into a container before the request; remove it on network error.
// The server's response fragment is the authoritative final state on success.
//
// Usage:
//   static constexpr html::id k_feed{"message-feed"};
//   htmx::optimistic_append(k_feed, html::div{styles::bubble, "Sending…"})
//
// Pending nodes carry data-optimistic-pending and are removed on send-error.

inline auto optimistic_append(const html::id& container, html::Node content) -> html::Node {
    const auto esc_id = detail::js_escape(container.name);
    const auto html_str = detail::js_escape(std::string(std::move(content)));
    return html::fragment(
        attr::on("htmx:before-request", std::format("revet.opt.appendPending('{}','{}')", esc_id, html_str)),
        attr::on("htmx:send-error", std::format("revet.opt.removePending('{}')", esc_id)));
}

inline auto optimistic_prepend(const html::id& container, html::Node content) -> html::Node {
    const auto esc_id = detail::js_escape(container.name);
    const auto html_str = detail::js_escape(std::string(std::move(content)));
    return html::fragment(
        attr::on("htmx:before-request", std::format("revet.opt.prependPending('{}','{}')", esc_id, html_str)),
        attr::on("htmx:send-error", std::format("revet.opt.removePending('{}')", esc_id)));
}

// ── Request Detection & Header Reading ────────────────────────────────────

inline auto is_request(const web::Request& req) -> bool {
    return req.headers.is("hx-request");
}

inline auto get_target(const web::Request& req) -> std::string {
    return req.headers.get("hx-target");
}

inline auto get_trigger(const web::Request& req) -> std::string {
    return req.headers.get("hx-trigger");
}

inline auto get_trigger_name(const web::Request& req) -> std::string {
    return req.headers.get("hx-trigger-name");
}

inline auto get_current_url(const web::Request& req) -> std::string {
    return req.headers.get("hx-current-url");
}

inline auto is_boosted(const web::Request& req) -> bool {
    return req.headers.is("hx-boosted");
}

// ── Response Header Helpers ───────────────────────────────────────────────

inline auto redirect(web::Response& resp, std::string_view url) -> web::Response& {
    resp.headers["hx-redirect"] = url;
    return resp;
}

inline auto reswap(web::Response& resp, std::string_view strategy) -> web::Response& {
    resp.headers["hx-reswap"] = strategy;
    return resp;
}

inline auto retarget(web::Response& resp, std::string_view selector) -> web::Response& {
    resp.headers["hx-retarget"] = selector;
    return resp;
}

inline auto trigger(web::Response& resp, std::string_view event) -> web::Response& {
    resp.headers["hx-trigger"] = event;
    return resp;
}

inline auto trigger_with_data(web::Response& resp, std::string_view json) -> web::Response& {
    resp.headers["hx-trigger"] = json;
    return resp;
}

inline auto refresh(web::Response& resp) -> web::Response& {
    resp.headers["hx-refresh"] = "true";
    return resp;
}

inline auto push_url(web::Response& resp, std::string_view url) -> web::Response& {
    resp.headers["hx-push-url"] = url;
    return resp;
}

inline auto replace_url(web::Response& resp, std::string_view url) -> web::Response& {
    resp.headers["hx-replace-url"] = url;
    return resp;
}

inline auto location(web::Response& resp, std::string_view url) -> web::Response& {
    resp.headers["hx-location"] = url;
    return resp;
}

inline auto stop_polling(web::Response& resp) -> web::Response& {
    resp.headers["hx-stop-polling"] = "true";
    return resp;
}

namespace sse {
inline auto connect(std::string_view url) -> html::Node {
    return html::attr("sse-connect", url);
}
// NOLINTNEXTLINE(bugprone-exception-escape): named for sse-swap, not a swap function
inline auto swap(std::string_view target) -> html::Node {
    return html::attr("sse-swap", target);
}
} // namespace sse

// ── Configuration & Script tags ───────────────────────────────────────────────
// CSP-safe htmx configuration via <meta name="htmx-config"> (no inline <script> needed).
inline auto config_meta(std::string_view json) -> html::Node {
    return html::meta{html::attr.name("htmx-config"), html::attr.content(json)};
}

// Removes htmx's 20 ms default settle delay on every swap and boosted navigation.
inline auto fast_config() -> html::Node {
    return config_meta(R"({"defaultSettleDelay":0})");
}

// Drop into html::head{} instead of CDN <script> tags. Deferred so they never
// block HTML parsing or FCP/LCP. Emits defaultSettleDelay:0 unless fast=false.
inline auto script_tag(std::string_view nonce = {}, bool fast = true) -> html::Node {
    html::Node tag = nonce.empty()
        ? html::script{html::attr.src("/_revet/htmx.js"), html::attr.defer()}
        : html::script{html::attr.src("/_revet/htmx.js"), html::attr.defer(), html::attr("nonce", nonce)};
    if (!fast) return tag;
    return html::fragment(fast_config(), std::move(tag));
}

// Required when using htmx::optimistic_* or any htmx::js::* op.
inline auto optimistic_script_tag(std::string_view nonce = {}) -> html::Node {
    if (!nonce.empty()) {
        return html::script{html::attr.src("/_revet/optimistic.js"), html::attr.defer(), html::attr("nonce", nonce)};
    }
    return html::script{html::attr.src("/_revet/optimistic.js"), html::attr.defer()};
}

} // namespace htmx
