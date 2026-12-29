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
    bool fast_htmx = true;        // sets defaultSettleDelay:0 when htmx_config is empty
    bool optimistic = false;      // needed for htmx::optimistic_* and htmx::js::*
    std::string_view htmx_config; // JSON for <meta name="htmx-config">
    std::string_view nonce;       // optional CSP nonce for <script> tags
};

// Progressive-enhancement Speculation Rules for MPA navigation prefetching
// (ignored by browsers without support; excludes auth/logout/API paths).
inline auto speculation_rules_prefetch(std::string_view eagerness = "moderate", std::string_view nonce = {}) -> Node {
    const std::string_view safe_eagerness =
        (eagerness == "immediate" || eagerness == "eager" || eagerness == "moderate" || eagerness == "conservative")
            ? eagerness
            : std::string_view("moderate");
    const std::string_view eff_nonce = nonce.empty() ? std::string_view(detail::csp_nonce()) : nonce;
    const std::string json = std::format(
        R"({{"prefetch":[{{"where":{{"and":[{{"href_matches":"/*"}},{{"not":{{"href_matches":"/logout"}}}},{{"not":{{"href_matches":"/logout/*"}}}},{{"not":{{"href_matches":"/api/*"}}}},{{"not":{{"selector_matches":"[rel~=nofollow]"}}}}]}},"eagerness":"{}"}}]}})",
        safe_eagerness);
    if (!eff_nonce.empty()) {
        return script{attr("type", "speculationrules"), attr.nonce(eff_nonce), raw(json)};
    }
    return script{attr("type", "speculationrules"), raw(json)};
}

inline auto standard_head(const HeadOptions& o, std::initializer_list<Node> extra = {}) -> Node {
    std::string out;
    out.reserve(1024);
    out.append("<head><meta charset=\"utf-8\"><meta name=\"viewport\" content=\"");
    sanitize::append_html_escaped(out, o.viewport);
    out.append("\">");
    if (!o.color_scheme.empty()) {
        out.append("<meta name=\"color-scheme\" content=\"");
        sanitize::append_html_escaped(out, o.color_scheme);
        out.append("\">");
    }
    out.append("<title>");
    sanitize::append_html_escaped(out, o.title);
    out.append("</title>");
    if (!o.description.empty()) {
        out.append("<meta name=\"description\" content=\"");
        sanitize::append_html_escaped(out, o.description);
        out.append("\">");
    }
    if (!o.theme_color.empty()) {
        out.append("<meta name=\"theme-color\" content=\"");
        sanitize::append_html_escaped(out, o.theme_color);
        out.append("\">");
    }
    if (!o.icon.empty()) {
        out.append("<link rel=\"icon\" href=\"");
        sanitize::append_html_escaped(out, sanitize::safe_url_view(o.icon));
        out.append("\">");
    }
    std::string_view eff_htmx_cfg = o.htmx_config;
    if (eff_htmx_cfg.empty() && o.htmx && o.fast_htmx) {
        eff_htmx_cfg = R"({"defaultSettleDelay":0})";
    }
    if (!eff_htmx_cfg.empty()) {
        out.append(R"(<meta name="htmx-config" content=")");
        sanitize::append_html_escaped(out, eff_htmx_cfg);
        out.append("\">");
    }
    const std::string_view eff_nonce = o.nonce.empty() ? std::string_view(detail::csp_nonce()) : o.nonce;
    if (o.theme_restore) {
        static constexpr std::string_view kThemeJs =
            "(function(){try{var t=localStorage.getItem('theme');"
            "if(t==='light'||t==='dark'){"
            "var m=document.querySelector('meta[name=\"color-scheme\"]');"
            "if(m)m.content=t;document.documentElement.dataset.theme=t;}}catch(e){}})()";
        if (eff_nonce.empty()) {
            out.append("<script>");
        } else {
            out.append("<script nonce=\"");
            sanitize::append_html_escaped(out, eff_nonce);
            out.append("\">");
        }
        out.append(kThemeJs);
        out.append("</script>");
    }
    out.append(collect_styles().str);
    if (o.htmx) {
        out.append(htmx::script_tag(eff_nonce, false).str);
    }
    if (o.optimistic) {
        out.append(htmx::optimistic_script_tag(eff_nonce).str);
    }
    for (const auto& n : extra) {
        out.append(n.str);
    }
    out.append("</head>");
    return raw(std::move(out));
}

} // namespace html
