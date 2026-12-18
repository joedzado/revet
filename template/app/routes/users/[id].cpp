#include "resources.hpp"

#include "queries.hpp"

#include <revet/csrf.hpp>
#include <revet/log.hpp>
#include <revet/web.hpp>

#include "json_models.hpp"

namespace {
const log::TuTag LOG(log::tags::ROUTES);

auto not_found_page(const web::Request& req, std::string_view id) -> web::Response {
    const auto content = html::div{styles::container, styles::page_content,
                                   html::a{styles::back_link, html::attr.href(urls::users), "← Users"},
                                   html::h1{styles::page_title, "Not found"}, html::p{"No user with id ", id, "."}};
    auto resp = layout_main(req, "Not Found — {{name}}", content);
    resp.status = web::status::not_found;
    return resp;
}

// revet keeps req alive until the handler finishes.
// NOLINTNEXTLINE(cppcoreguidelines-avoid-reference-coroutine-parameters)
auto render_get(const web::Request& req) -> web::Task<web::Response> {
    const auto id = req.params.get("id");
    const auto iid = req.params.as<int>("id"); // nullopt for "abc", "1x" or out of range
    if (!iid) {
        co_return not_found_page(req, id);
    }
    const auto db = resources::users_db();
    const auto rows = co_await queries::users::find_by_id(db, {.id = *iid});
    if (rows.empty()) {
        co_return not_found_page(req, id);
    }

    const auto& u = rows.at(0);
    const std::string initial = u.name.empty() ? "?" : std::string{u.name.at(0)};

    const auto content = html::div{
        styles::container,
        styles::page_content,
        html::a{styles::back_link, html::attr.href(urls::users), "← Users"},
        html::div{styles::profile_hero, html::div{styles::profile_avatar, initial},
                  html::h1{styles::profile_name, u.name}},
        html::div{styles::detail_card,
                  html::div{styles::detail_row, html::span{styles::detail_label, "Email"},
                            html::span{styles::detail_value, u.email}},
                  html::div{styles::detail_row, html::span{styles::detail_label, "ID"},
                            html::span{styles::detail_value, "#" + u.id}}},
        html::div{
            styles::danger_zone,
            html::button{html::attr.type("button"), styles::btn, styles::btn_danger,
                         html::attr.commandfor("delete-user-dialog"), html::attr.command("show-modal"), "Delete User"},
            html::dialog{
                html::attr.id("delete-user-dialog"), html::attr.closedby("any"),
                html::attr.aria("labelledby", "delete-user-title"), styles::confirm_dialog,
                html::h2{html::attr.id("delete-user-title"), "Delete this user?"},
                html::p{"This removes ", u.name, " permanently."},
                html::form{html::attr.post(), html::attr.action(urls::users__id__delete(u.id)), web::csrf::field(req),
                           html::div{styles::form_actions,
                                     html::button{html::attr.type("button"), styles::btn, styles::btn_secondary,
                                                  html::attr.commandfor("delete-user-dialog"),
                                                  html::attr.command("close"), "Cancel"},
                                     html::submit{styles::btn, styles::btn_danger, "Delete User"}}}}}};

    co_return layout_main(req, u.name + " — {{name}}", content);
}
} // namespace
