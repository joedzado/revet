#pragma once
#include "css.hpp"

#include <algorithm>
#include <atomic>
#include <format>
#include <initializer_list>
#include <string>
#include <string_view>

// ── ui:: CSS-only interactive components ──────────────────────────────────────
//
// All static CSS lives in the project stylesheet (fixed class names prefixed
// ui-<component>-<role>). Only two things are generated at render time:
//   1. Per-instance view-timeline bindings (scroll_pin)
//   2. Per-instance body:has(#id:checked) blocks (theme_toggle CSS vars, tabs panels)
//
// detail::cls() emits a fixed class name into the element tree without
// injecting rules — the stylesheet already has them.

namespace ui {

namespace detail {
inline auto cls(std::string_view name) -> html::Node {
    return html::Node{html::raw_tag{}, html::detail::make_class_token(name)};
}

// Restricts an ID used inside CSS selectors (#id) to safe identifier characters.
inline auto sanitize_css_ident(std::string_view s) -> std::string {
    std::string out;
    out.reserve(s.size());
    for (const char c : s) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_') {
            out += c;
        }
    }
    return out;
}

// Restricts a simple CSS scope selector (e.g. "body", "#wrap", ".box") to safe selector characters.
inline auto sanitize_css_selector(std::string_view s) -> std::string {
    std::string out;
    out.reserve(s.size());
    for (const char c : s) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_' ||
            c == '#' || c == '.') {
            out += c;
        }
    }
    return out.empty() ? std::string("body") : out;
}
} // namespace detail

// ── CSS helpers ───────────────────────────────────────────────────────────────

inline auto smooth_scroll() -> html::Node {
    html::detail::ui_css_registry().emplace("smooth_scroll", "html{scroll-behavior:smooth}");
    return {};
}

inline auto reduced_motion() -> html::Node {
    html::detail::ui_css_registry().emplace("reduced_motion",
                                            "@media(prefers-reduced-motion:reduce)"
                                            "{*,*::before,*::after{animation-duration:.01ms!important;"
                                            "transition-duration:.01ms!important;scroll-behavior:auto!important}}");
    return {};
}

inline auto auto_dark() -> html::Node {
    html::detail::ui_css_registry().emplace("auto_dark", "@media(prefers-color-scheme:dark)"
                                                         "{.ui-modal,.ui-dropdown-menu{color-scheme:dark}}");
    return {};
}

// scroll_animations() is a no-op — CSS lives in the project stylesheet.
inline auto scroll_animations() -> html::Node {
    return {};
}

// Apply to any element: CSS lives in the project stylesheet (.ui-scroll-anim).
// Only bad_alloc can throw here, and that is fatal at startup anyway.
// NOLINTNEXTLINE(bugprone-throwing-static-initialization,cert-err58-cpp)
inline const html::Node scroll_anim{html::raw_tag{}, " .ui-scroll-anim"};

// ── toggle ────────────────────────────────────────────────────────────────────
// ui::toggle("id", "Label", content) — native <details>/<summary>, zero JS.

inline auto toggle(std::string_view id, std::string_view label, html::Node content) -> html::Node {
    html::Buf b(192 + id.size() + label.size() + content.str.size());
    b.raw("<details id=\"uitgl-").text(id).raw("\" class=\"ui-tgl-wrap\"><summary class=\"ui-tgl-btn\">");
    b.text(label);
    b.raw("<span class=\"ui-tgl-arrow\" aria-hidden=\"true\">&#x203A;</span></summary><div class=\"ui-tgl-body\">");
    b.raw(content.str);
    b.raw("</div></details>");
    return std::move(b).node();
}

// ── accordion ─────────────────────────────────────────────────────────────────
// ui::accordion({{"Title", html::p{"Body"}}, ...}, /*optional exclusive group*/ "faq")

struct accordion_item {
    std::string_view title;
    html::Node body;
};

inline auto accordion(std::initializer_list<accordion_item> items, std::string_view group_name = "") -> html::Node {
    std::size_t est = 64;
    for (const auto& item : items) {
        est += 96 + group_name.size() + item.title.size() + item.body.str.size();
    }
    html::Buf b(est);
    b.raw("<div class=\"ui-acc-wrap\">");
    for (const auto& item : items) {
        b.raw("<details");
        if (!group_name.empty()) {
            b.attr_unchecked("name", group_name);
        }
        b.raw("><summary>").text(item.title).raw("</summary><div class=\"ui-acc-body\">");
        b.raw(item.body.str);
        b.raw("</div></details>");
    }
    b.raw("</div>");
    return std::move(b).node();
}

// ── modal ─────────────────────────────────────────────────────────────────────
// ui::modal("id", trigger_node, body_node)
// Native <dialog closedby="any"> + Invoker Commands (commandfor/command), zero JS:
// showModal() handles top-layer, focus trap, inert background, Escape, and light-dismiss.

inline auto modal(std::string_view id, html::Node trigger, html::Node body) -> html::Node {
    html::Buf b(256 + (id.size() * 3) + trigger.str.size() + body.str.size());
    b.raw("<button type=\"button\"")
        .attr_unchecked("commandfor", id)
        .raw(" command=\"show-modal\" class=\"ui-modal-btn\">")
        .raw(trigger.str)
        .raw("</button><dialog")
        .id(id)
        .raw(" closedby=\"any\" class=\"ui-modal\">")
        .raw(body.str)
        .raw("<div class=\"ui-modal-close\"><button type=\"button\"")
        .attr_unchecked("commandfor", id)
        .raw(" command=\"close\" class=\"ui-modal-btn\">Close</button></div></dialog>");
    return std::move(b).node();
}

// ── dropdown ──────────────────────────────────────────────────────────────────
// ui::dropdown(trigger_node, items_node)
// Native Popover API (popover="auto" + popovertarget): top-layer, implicit anchor,
// light-dismiss, and Escape with zero JS and no checkbox/backdrop hacks.

inline auto dropdown_item(std::string_view label, std::string_view href = "") -> html::Node {
    html::Buf b(80 + label.size() + href.size());
    if (!href.empty()) {
        b.raw("<a").href(href).raw(" class=\"ui-dd-item\">").text(label).raw("</a>");
    } else {
        b.raw("<button type=\"button\" class=\"ui-dd-item\">").text(label).raw("</button>");
    }
    return std::move(b).node();
}

inline auto dropdown(html::Node trigger, html::Node items, std::string_view id = "dd") -> html::Node {
    static std::atomic<int> counter{0};
    const int seq = counter.fetch_add(1, std::memory_order_relaxed);
    html::Buf b(192 + (id.size() * 2) + trigger.str.size() + items.str.size());
    b.raw("<div class=\"ui-dd-wrap\"><button type=\"button\" class=\"ui-dd-trigger\" popovertarget=\"")
        .text(id)
        .raw("-")
        .text(seq)
        .raw("\">")
        .raw(trigger.str)
        .raw("</button><div id=\"")
        .text(id)
        .raw("-")
        .text(seq)
        .raw("\" popover=\"auto\" class=\"ui-dd-menu\">")
        .raw(items.str)
        .raw("</div></div>");
    return std::move(b).node();
}

// ── tabs ──────────────────────────────────────────────────────────────────────
// ui::tabs("group-id", {{"tab-id", "Label", content}, ...})
// Static classes in stylesheet; one display:block rule per panel stays inline
// because it maps a stable caller-provided radio ID to a panel ID.

struct tab_item {
    std::string_view id;
    std::string_view label;
    html::Node content;
};

inline auto tabs(std::string_view base_id, std::initializer_list<tab_item> items) -> html::Node {
    const auto safe_base = detail::sanitize_css_ident(base_id);
    std::size_t est = 128;
    for (const auto& item : items) {
        est += 220 + (safe_base.size() * 4) + (item.id.size() * 4) + item.label.size() + item.content.str.size();
    }
    html::Buf b(est);
    std::string safe_item;
    safe_item.reserve(32);

    b.raw("<style>");
    for (const auto& item : items) {
        safe_item.clear();
        for (const char c : item.id) {
            if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_') {
                safe_item.push_back(c);
            }
        }
        b.raw("body:has(#")
            .raw(safe_base)
            .raw("-")
            .raw(safe_item)
            .raw(":checked) #uitabp-")
            .raw(safe_base)
            .raw("-")
            .raw(safe_item)
            .raw("{display:block}");
    }
    b.raw("</style><div class=\"ui-tab-wrap\"><div role=\"tablist\" class=\"ui-tab-nav\">");
    bool first = true;
    for (const auto& item : items) {
        safe_item.clear();
        for (const char c : item.id) {
            if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_') {
                safe_item.push_back(c);
            }
        }
        b.raw("<input type=\"radio\" name=\"")
            .raw(safe_base)
            .raw("\" id=\"")
            .raw(safe_base)
            .raw("-")
            .raw(safe_item)
            .raw("\" class=\"ui-tab-radio\"");
        if (first) {
            b.raw(" checked");
            first = false;
        }
        b.raw("><label for=\"")
            .raw(safe_base)
            .raw("-")
            .raw(safe_item)
            .raw("\" class=\"ui-tab-label\">")
            .text(item.label)
            .raw("</label>");
    }
    b.raw("</div>");
    for (const auto& item : items) {
        safe_item.clear();
        for (const char c : item.id) {
            if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_') {
                safe_item.push_back(c);
            }
        }
        b.raw("<div id=\"uitabp-")
            .raw(safe_base)
            .raw("-")
            .raw(safe_item)
            .raw("\" role=\"tabpanel\" class=\"ui-tab-panel\">")
            .raw(item.content.str)
            .raw("</div>");
    }
    b.raw("</div>");
    return std::move(b).node();
}

// ── tooltip ───────────────────────────────────────────────────────────────────
// ui::tooltip(trigger_node, "Tooltip text")

inline auto tooltip(html::Node trigger, std::string_view tip) -> html::Node {
    html::Buf b(96 + trigger.str.size() + tip.size());
    b.raw("<span class=\"ui-tip-wrap\">")
        .raw(trigger.str)
        .raw("<span role=\"tooltip\" class=\"ui-tip-text\">")
        .text(tip)
        .raw("</span></span>");
    return std::move(b).node();
}

// ── carousel ──────────────────────────────────────────────────────────────────
// ui::carousel({node1, node2, node3})

inline auto carousel_item(html::Node content) -> html::Node {
    html::Buf b(36 + content.str.size());
    b.raw("<div class=\"ui-car-item\">").raw(content.str).raw("</div>");
    return std::move(b).node();
}
inline auto carousel(std::initializer_list<html::Node> items) -> html::Node {
    std::size_t est = 36;
    for (const auto& item : items) {
        est += 36 + item.str.size();
    }
    html::Buf b(est);
    b.raw("<div class=\"ui-car-wrap\">");
    for (const auto& item : items) {
        b.raw("<div class=\"ui-car-item\">").raw(item.str).raw("</div>");
    }
    b.raw("</div>");
    return std::move(b).node();
}
inline auto carousel(html::Node items) -> html::Node {
    return html::div{detail::cls("ui-car-wrap"), std::move(items)};
}

// ── scroll_pin ────────────────────────────────────────────────────────────────
// Sticky-scroll card. Static classes in stylesheet; only the per-instance
// view-timeline name is generated here.

inline auto scroll_pin(html::Node content) -> html::Node {
    static std::atomic<int> sp_counter{0};
    const auto n = sp_counter++;
    const auto outer_id = std::format("sp-o-{}", n);
    const auto card_id = std::format("sp-c-{}", n);
    const auto tl_name = std::format("--sp{}", n);
    const std::string inst_css = "#" + outer_id + "{view-timeline:" + tl_name +
                                 " block}"
                                 "#" +
                                 card_id +
                                 "{"
                                 "animation:_ui_pin linear both;"
                                 "animation-timeline:" +
                                 tl_name +
                                 ";"
                                 "animation-range:entry 0% exit 100%"
                                 "}";
    return html::style{html::raw(inst_css)} + html::div{
                                                  detail::cls("ui-sp-outer"),
                                                  html::attr.id(outer_id),
                                                  html::div{
                                                      detail::cls("ui-sp-sticky"),
                                                      html::div{
                                                          detail::cls("ui-sp-card"),
                                                          html::attr.id(card_id),
                                                          std::move(content),
                                                      },
                                                  },
                                              };
}

// ── sidebar ───────────────────────────────────────────────────────────────────
// ui::sidebar("id", sidebar_node, main_node)

inline auto sidebar(std::string_view id, html::Node sidebar_content, html::Node main_content) -> html::Node {
    const auto fid = std::format("uisb-{}", id);
    return html::div{
        detail::cls("ui-sb-root"),
        html::input{html::attr.type("checkbox"), html::attr.id(fid), detail::cls("ui-sb-cb")},
        html::label{
            html::attr.for_(fid),
            detail::cls("ui-sb-toggle"),
            html::raw("&#x2630; Toggle sidebar"),
        },
        html::div{
            detail::cls("ui-sb-wrap"),
            html::div{detail::cls("ui-sb-sidebar"), std::move(sidebar_content)},
            html::div{detail::cls("ui-sb-main"), std::move(main_content)},
        },
    };
}

// ── theme_toggle ──────────────────────────────────────────────────────────────
// ui::theme_toggle("id", init_dark, "/toggle-path")
// Sun/moon icon swap uses static sibling selector in stylesheet.
// Body CSS variables remain instance CSS (body:has(#id) must be body-scoped).

inline auto theme_toggle(std::string_view id, bool init_dark = false, std::string_view toggle_path = "",
                         std::string_view scope = "body") -> html::Node {
    const auto safe_id = detail::sanitize_css_ident(id);
    const auto safe_scope = detail::sanitize_css_selector(scope);
    const auto fid = std::format("uitm-{}", safe_id);
    // Scoped toggles pin light as the base so the toggle is bidirectional
    // regardless of page theme. Page-level (body) inherits system default.
    std::string inst_css;
    if (safe_scope != "body") {
        inst_css += std::format("{}{{", safe_scope) +
                    "--bg:#f4f1eb;--surface:#eae7e0;--surface2:#dedad2;--border:#cdc9bf;"
                    "--text:#1b1916;--muted:#6c6860;--accent:#2563eb;--accent-dim:#1d4ed8;"
                    "--accent-fg:#fff;--code-bg:#e4e0d8;--code-fg:#1e293b;"
                    "--ok:#166534;--ok-bg:#dcfce7;--ok-bd:#86efac;"
                    "--err:#991b1b;--err-bg:#fee2e2;--err-bd:#fca5a5}";
    }
    inst_css += std::format("{}:has(#{}:checked){{", safe_scope, fid) +
                "--bg:#060b14;--surface:#0c1220;--surface2:#111927;--border:#1c2a3a;"
                "--text:#e0e8f4;--muted:#7086a0;--accent:#38bdf8;--accent-dim:#0ea5e9;"
                "--accent-fg:#001220;--code-bg:#040810;--code-fg:#7dd3fc;"
                "--ok:#4ade80;--ok-bg:#042011;--ok-bd:#166534;"
                "--err:#fca5a5;--err-bg:#3b0808;--err-bd:#991b1b}";
    const auto htmx_attrs = toggle_path.empty()
                                ? html::Node{}
                                : html::fragment(html::attr("hx-post", sanitize::safe_url(toggle_path)),
                                                 html::attr("hx-trigger", "change"), html::attr("hx-swap", "none"));
    return html::style{html::raw(inst_css)} +
           html::input{html::attr.type("checkbox"), html::attr.id(fid), detail::cls("ui-tm-cb"),
                       init_dark ? html::attr.checked() : html::Node{}, htmx_attrs} +
           html::label{
               html::attr.for_(fid),
               html::attr.aria_label("Toggle dark mode"),
               detail::cls("ui-tm-label"),
               html::span{detail::cls("ui-tm-sun"), html::attr.aria("hidden", "true"), html::raw("&#x2600;&#xFE0F;")},
               html::span{detail::cls("ui-tm-moon"), html::attr.aria("hidden", "true"), html::raw("&#x1F319;")},
           };
}

// Scoped theme toggle — no server-side persistence, scope is a CSS selector wrapping the widget.
// Avoids the empty-string toggle_path workaround: ui::scoped_theme_toggle("id", false, "#wrap")
inline auto scoped_theme_toggle(std::string_view id, bool init_dark, std::string_view scope) -> html::Node {
    return theme_toggle(id, init_dark, "", scope);
}

// ── js utilities ─────────────────────────────────────────────────────────────
// Each function registers a global event-delegation handler (idempotent via emplace)
// and returns an attribute bundle that activates the behavior on the element.
// Handlers work with HTMX-swapped content because they delegate from document.
//
// Integration with HTMX search:
//   html::input{ui::js::debounce(400), htmx::attr::trigger("debounced"), hx_get("/search")}

namespace js {

// Textarea grows to fit content as user types.
inline auto auto_resize() -> html::Node {
    html::detail::ui_js_registry().emplace(
        "auto_resize", "document.addEventListener('input',e=>{if(e.target.matches('[data-autoresize]')){"
                       "e.target.style.height='auto';e.target.style.height=e.target.scrollHeight+'px'}});");
    return html::Node{html::raw_tag{}, " data-autoresize=\"\""};
}

// Shows character count (and optional max) in element with given id.
// html::textarea{ui::js::char_counter("my-count"), html::attr.maxlength("500")},
// html::span{html::attr.id("my-count"), "0"}
inline auto char_counter(std::string_view counter_id) -> html::Node {
    html::detail::ui_js_registry().emplace(
        "char_counter", "document.addEventListener('input',e=>{const t=e.target;if(!t.dataset.charCounter)return;"
                        "const el=document.getElementById(t.dataset.charCounter);if(el)"
                        "el.textContent=t.value.length+(t.maxLength>0?'/'+t.maxLength:'')});");
    return html::attr.data("char-counter", counter_id);
}

// Asks before a form submits; put it on the form or on its submit button.
// Works under strict CSP, unlike an inline onclick="return confirm(...)".
inline auto confirm(std::string_view message) -> html::Node {
    html::detail::ui_js_registry().emplace(
        "confirm", "document.addEventListener('submit',e=>{"
                   "const m=e.submitter?.dataset.confirm??e.target.dataset.confirm;"
                   "if(m&&!window.confirm(m))e.preventDefault()},true);");
    return html::attr.data("confirm", message);
}

// Selects the field's whole text when it is clicked or focused (one-time secrets, share links).
inline auto select_on_focus() -> html::Node {
    html::detail::ui_js_registry().emplace(
        "select_on_focus", "document.addEventListener('focusin',e=>{"
                           "if(e.target.matches?.('[data-select-on-focus]'))e.target.select()});");
    return html::Node{html::raw_tag{}, " data-select-on-focus=\"\""};
}

// Fires a 'debounced' event after user stops typing for `ms` milliseconds.
// Use with hx-trigger="debounced" for HTMX live search without spamming requests.
inline auto debounce(int ms = 300) -> html::Node {
    html::detail::ui_js_registry().emplace(
        "debounce", "const _cw_db=new Map();"
                    "document.addEventListener('input',e=>{"
                    "const t=e.target;if(!('debounceMs'in t.dataset))return;"
                    "clearTimeout(_cw_db.get(t));"
                    "_cw_db.set(t,setTimeout(()=>t.dispatchEvent(new Event('debounced',{bubbles:true})),"
                    "+(t.dataset.debounceMs||300)))});");
    return html::attr.data("debounce-ms", std::format("{}", ms));
}

// Element is clicked when key combo fires (skipped when focus is in an input).
// Combo format: "cmd+k", "ctrl+shift+p", "escape", etc.
inline auto kbd(std::string_view combo) -> html::Node {
    html::detail::ui_js_registry().emplace("kbd", "document.addEventListener('keydown',e=>{"
                                                  "if(['INPUT','TEXTAREA','SELECT'].includes(e.target.tagName))return;"
                                                  "const k=(e.metaKey?'cmd+':e.ctrlKey?'ctrl+':e.altKey?'alt+':'')"
                                                  "+(e.shiftKey?'shift+':'')+e.key.toLowerCase();"
                                                  "document.querySelectorAll('[data-kbd]').forEach(el=>{"
                                                  "if(el.dataset.kbd===k){e.preventDefault();el.click()}})});");
    return html::attr.data("kbd", combo);
}

// Triggers the browser Web Share API (mobile-first; no-op on unsupported browsers).
// Optional title/url override; defaults to document.title and current URL.
inline auto share(std::string_view title = "", std::string_view url = "") -> html::Node {
    html::detail::ui_js_registry().emplace("share", "document.addEventListener('click',e=>{"
                                                    "const t=e.target.closest('[data-share]');if(!t)return;"
                                                    "navigator.share?.({title:t.dataset.shareTitle||document.title,"
                                                    "url:t.dataset.shareUrl||location.href}).catch(()=>{})});");
    return html::fragment(html::Node{html::raw_tag{}, " data-share=\"\""},
                          title.empty() ? html::Node{} : html::attr.data("share-title", title),
                          url.empty() ? html::Node{} : html::attr.data("share-url", url));
}

// Hidden when at top of page; shown when scrolled; scrolls to top on click.
// html::button{ui::js::scroll_to_top(), "↑ Top"}
inline auto scroll_to_top() -> html::Node {
    html::detail::ui_js_registry().emplace(
        "scroll_to_top", "{const s=new IntersectionObserver(([e])=>"
                         "document.querySelectorAll('[data-scroll-top]').forEach(el=>"
                         "el.toggleAttribute('hidden',e.isIntersecting)));"
                         "const d=document.createElement('div');document.body.prepend(d);s.observe(d);"
                         "document.addEventListener('click',e=>{"
                         "if(e.target.closest('[data-scroll-top]'))window.scrollTo({top:0,behavior:'smooth'})})}");
    return html::Node{html::raw_tag{}, " data-scroll-top=\"\" hidden"};
}

// Requests geolocation and fills target input with "lat,lng".
// html::button{ui::js::geolocate("#coords"), "Use my location"}
// html::input{html::attr.id("coords"), ...}
inline auto geolocate(std::string_view target_selector) -> html::Node {
    html::detail::ui_js_registry().emplace("geolocate", "document.addEventListener('click',e=>{"
                                                        "const t=e.target.closest('[data-geolocate]');if(!t)return;"
                                                        "navigator.geolocation.getCurrentPosition(p=>{"
                                                        "const el=document.querySelector(t.dataset.geoTarget);"
                                                        "if(el)el.value=p.coords.latitude+','+p.coords.longitude},"
                                                        "{enableHighAccuracy:true})});");
    return html::fragment(html::Node{html::raw_tag{}, " data-geolocate=\"\""},
                          html::attr.data("geo-target", target_selector));
}

// Toggles fullscreen on target element (default: entire page).
// html::button{ui::js::fullscreen(), "⛶"}
// html::button{ui::js::fullscreen("#video"), "⛶"}
inline auto fullscreen(std::string_view target = "") -> html::Node {
    html::detail::ui_js_registry().emplace(
        "fullscreen", "document.addEventListener('click',e=>{"
                      "const t=e.target.closest('[data-fullscreen]');if(!t)return;"
                      "let el=document.documentElement;"
                      "if(t.dataset.fullscreenTarget){try{el=document.querySelector(t.dataset.fullscreenTarget)}"
                      "catch{return}}"
                      "if(!el)return;"
                      "document.fullscreenElement?document.exitFullscreen():el.requestFullscreen()});");
    return html::fragment(html::Node{html::raw_tag{}, " data-fullscreen=\"\""},
                          target.empty() ? html::Node{} : html::attr.data("fullscreen-target", target));
}

// Catches Ctrl+V image paste and populates a file input within the zone.
// html::form{ui::js::paste_zone(),
//   html::input{html::attr.type("file"), html::attr("data-paste-input","")}}
inline auto paste_zone() -> html::Node {
    html::detail::ui_js_registry().emplace(
        "image_paste", "document.addEventListener('paste',e=>{"
                       "const z=document.querySelector('[data-paste-zone]');if(!z)return;"
                       "const f=[...e.clipboardData.files].find(f=>f.type.startsWith('image/'));"
                       "if(!f)return;"
                       "const inp=z.querySelector('[data-paste-input]')||z.querySelector('input[type=\"file\"]');"
                       "if(!inp)return;"
                       "const dt=new DataTransfer();dt.items.add(f);inp.files=dt.files;"
                       "inp.dispatchEvent(new Event('change',{bubbles:true}))});");
    return html::Node{html::raw_tag{}, " data-paste-zone=\"\""};
}

} // namespace js

// ── clipboard ─────────────────────────────────────────────────────────────────
// Returns a data-* attribute, handled by a delegated listener; applies to any element.
// The text/url is stored in a data attribute — never embedded in the JS — so
// no escaping or injection issues regardless of content.
//
//   html::button{ui::clipboard::text(page_url), "Copy Link"}
//   html::button{ui::clipboard::image("/avatar.png"), "Copy Image"}
//   html::span{ui::clipboard::text(code_snippet), "📋"}
//   html::img{html::attr.src(url), ui::clipboard::image(url)}

namespace clipboard {

inline auto text(std::string_view value) -> html::Node {
    html::detail::ui_js_registry().emplace(
        "clipboard", "document.addEventListener('click',e=>{"
                     "const el=e.target.closest('[data-copy-text]');if(!el)return;"
                     "navigator.clipboard?.writeText(el.dataset.copyText).then(()=>{"
                     "if(el._cwPrev===undefined)el._cwPrev=el.textContent;"
                     "el.textContent='Copied!';clearTimeout(el._cwt);"
                     "el._cwt=setTimeout(()=>{el.textContent=el._cwPrev;el._cwPrev=undefined},1400);"
                     "}).catch(()=>{});});");
    return html::attr.data("copy-text", value);
}

inline auto image(std::string_view url) -> html::Node {
    html::detail::ui_js_registry().emplace(
        "clipboard_image", "document.addEventListener('click',e=>{"
                           "const el=e.target.closest('[data-copy-url]');if(!el)return;"
                           "fetch(el.dataset.copyUrl).then(r=>r.blob())"
                           ".then(b=>navigator.clipboard?.write([new ClipboardItem({[b.type]:b})])).catch(()=>{});});");
    return html::attr.data("copy-url", url);
}

// Convenience: pre-built button. Use text()/image() directly for custom elements.
inline auto btn(std::string_view value, std::string_view label = "Copy") -> html::Node {
    return html::button{html::attr.type("button"), text(value), label};
}

inline auto image_btn(std::string_view url, std::string_view label = "Copy Image") -> html::Node {
    return html::button{html::attr.type("button"), image(url), label};
}

} // namespace clipboard

} // namespace ui
