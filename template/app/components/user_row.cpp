#include "models.hpp"

#include "styles.hpp"

#include "routes.hpp"

#include <revet/web.hpp>

// One user in a list: avatar initial, name and email, linking to the user's page.
[[revet::export]]
auto user_row(const User& u) -> html::Node {
    const std::string initial = u.name.empty() ? "?" : std::string{u.name.at(0)};
    return html::a{
        styles::user_row,
        html::attr.href(urls::users__id_(u.id)),
        html::div{styles::user_avatar, initial},
        html::div{styles::user_info, html::div{styles::user_name, u.name}, html::div{styles::user_email, u.email}},
        html::span{styles::user_id, "#" + u.id},
        html::span{styles::user_row_arrow, "→"}};
}
