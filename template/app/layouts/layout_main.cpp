#include "queries.hpp"

#include "styles.hpp"

#include "routes.hpp"

#include <revet/csrf.hpp>
#include <revet/htmx.hpp>
#include <revet/page.hpp>
#include <revet/web.hpp>
#include <utility>

namespace {
constexpr html::id SB_ID{"sb-toggle"};
} // namespace

[[revet::export]]
auto layout_main(const web::Request& req, std::string_view title, html::Node inner) -> web::Response {
    const auto db = resources::users_db();
    const auto count_rows = queries::users::sync_count(db);
    const int user_count = (!count_rows.empty() && !count_rows.at(0).empty() && !count_rows.at(0).at(0).empty())
                               ? std::stoi(count_rows.at(0).at(0))
                               : 0;

    // The section comes from the URL, not the page title: /users/7 is under Users whatever the user's name.
    const std::string_view path = req.path;
    const auto nav_link = [path](std::string_view href, std::string_view label) -> html::a {
        const bool is_active =
            path == href || (href != urls::index && path.starts_with(href) && path.substr(href.size()).starts_with('/'));
        if (is_active) {
            return html::a{styles::sidebar_link, styles::active, html::attr.href(href),
                           html::attr.aria("current", "page"), label};
        }
        return html::a{styles::sidebar_link, html::attr.href(href), label};
    };

    const auto sidebar = html::aside{
        styles::sidebar,
        html::div{styles::sidebar_brand, html::a{styles::brand_link, html::attr.href(urls::index), "{{name}}"}},
        html::nav{styles::sidebar_nav, html::attr.aria_label("Primary"), html::span{styles::sidebar_label, "Navigate"},
                  nav_link(urls::index, "Dashboard"), nav_link(urls::users, "Users"),
                  nav_link(urls::about, "About")},
        html::div{styles::sidebar_stats, html::span{styles::sidebar_label, "Live Data"},
                  html::div{styles::sidebar_stat_box, html::div{styles::sidebar_stat_num, user_count},
                            html::div{styles::sidebar_stat_desc, "users in database"}}},
        html::div{styles::sidebar_footer, html::span{styles::tech_badge, "C++23"},
                  html::span{styles::tech_badge, "htmx"}, html::span{styles::tech_badge, "SQLite"},
                  html::span{styles::tech_badge, "CSS"}}};

    const auto header =
        html::header{styles::topbar, html::a{styles::skip_link, html::attr.href("#main-content"), "Skip to content"},
                     html::label{SB_ID.for_(), styles::btn_icon, html::attr.aria_label("Toggle navigation"), "☰"},
                     html::span{styles::topbar_title, title}};

    return web::to_response(html::html_doc{
        html::lang("en"),
        html::standard_head({.title = title, .optimistic = true}, {html::speculation_rules_prefetch()}),
        html::body{web::csrf::htmx_headers(req), html::checkbox{SB_ID, styles::sb_toggle_input}, sidebar,
                   html::div{styles::main_wrapper, header,
                             html::main_el{html::attr.id("main-content"), styles::main_content, std::move(inner)},
                             html::footer{html::span{"Built with revet — C++23 server-rendered framework"},
                                          html::span{"© 2026 {{name}}"}}}}});
}
