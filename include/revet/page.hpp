#pragma once
// The <head> every Revet page repeats: charset, viewport, title, theme restore, styles, htmx.
//
//   html::html_doc{html::lang("en"),
//       html::standard_head({.title = title, .theme_color = "#111111"}, {scripts::chart_tag()}),
//       html::body{...},
//   }

#include "css.hpp"

#include <initializer_list>
#include <string>
#include <string_view>

#include "htmx.hpp"

namespace html {

struct HeadOptions {
    std::string_view title;
    std::string_view description;                 // <meta name="description">
    std::string_view theme_color;                 // <meta name="theme-color">
    std::string_view color_scheme = "light dark"; // <meta name="color-scheme">
    std::string_view viewport = "width=device-width,initial-scale=1";
    std::string_view icon; // <link rel="icon" href=...>
    // Off by default: CSS `color-scheme: light dark` + `light-dark()` follows OS
    // preference with zero JS. Enable only when offering a manual scheme toggle.
    bool theme_restore = false;
    bool htmx = true;
    bool optimistic = false;      // needed for htmx::optimistic_* and htmx::js::*
    std::string_view htmx_config; // JSON for <meta name="htmx-config">
    std::string_view nonce;       // optional CSP nonce for <script> tags
};

// Progressive-enhancement Speculation Rules for MPA navigation prefetching
// (ignored by browsers without support; excludes auth/logout/API paths).
inline auto speculation_rules_prefetch(std::string_view eagerness = "moderate", std::string_view nonce = {}) -> Node {
    const std::string json = std::format(
        R"({{"prefetch":[{{"where":{{"and":[{{"href_matches":"/*"}},{{"not":{{"href_matches":"/logout"}}}},{{"not":{{"href_matches":"/logout/*"}}}},{{"not":{{"href_matches":"/api/*"}}}},{{"not":{{"selector_matches":"[rel~=nofollow]"}}}}]}},"eagerness":"{}"}}]}})",
        sanitize::html_escape(eagerness));
    if (!nonce.empty()) {
        return script{attr("type", "speculationrules"), attr.nonce(nonce), raw(json)};
    }
    return script{attr("type", "speculationrules"), raw(json)};
}

inline auto standard_head(const HeadOptions& o, std::initializer_list<Node> extra = {}) -> Node {
    std::string out = "<head>";
    out += meta{attr.charset("utf-8")}.str;
    out += meta{attr.name("viewport"), attr.content(o.viewport)}.str;
    if (!o.color_scheme.empty()) {
        out += meta{attr.name("color-scheme"), attr.content(o.color_scheme)}.str;
    }
    out += title{o.title}.str;
    if (!o.description.empty()) {
        out += meta{attr.name("description"), attr.content(o.description)}.str;
    }
    if (!o.theme_color.empty()) {
        out += meta{attr.name("theme-color"), attr.content(o.theme_color)}.str;
    }
    if (!o.icon.empty()) {
        out += link{attr.rel("icon"), attr.href(o.icon)}.str;
    }
    if (!o.htmx_config.empty()) {
        out += meta{attr.name("htmx-config"), attr.content(o.htmx_config)}.str;
    }
    if (o.theme_restore) {
        const auto js = raw("(function(){try{var t=localStorage.getItem('theme');"
                            "if(t==='light'||t==='dark'){"
                            "var m=document.querySelector('meta[name=\"color-scheme\"]');"
                            "if(m)m.content=t;document.documentElement.dataset.theme=t;}}catch(e){}})()");
        out += o.nonce.empty() ? script{js}.str : script{attr.nonce(o.nonce), js}.str;
    }
    out += collect_styles().str;
    if (o.htmx) {
        out += htmx::script_tag(o.nonce).str;
    }
    if (o.optimistic) {
        out += htmx::optimistic_script_tag(o.nonce).str;
    }
    for (const auto& n : extra) {
        out += n.str;
    }
    out += "</head>";
    return raw(std::move(out));
}

} // namespace html
