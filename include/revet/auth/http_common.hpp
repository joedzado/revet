#pragma once

// Helpers shared by the auth JSON endpoints (magic_http, passkeys_http).

#include <expected>
#include <optional>
#include <string_view>

#include "../web.hpp"
#include "tokens.hpp"

namespace web::auth::http_detail {

// No Authorization header: nullopt, fine. One that is not a Bearer token that verifies: a 401,
// never a quiet downgrade to anonymous.
inline auto optional_user(const web::Request& req) -> std::expected<std::optional<tokens::Principal>, web::Response> {
    const auto header = req.headers.get("authorization");
    if (header.empty()) {
        return std::optional<tokens::Principal>{};
    }
    if (!std::string_view(header).starts_with("Bearer ")) {
        return std::unexpected(web::api::error(web::status::unauthorized, "unauthorized"));
    }
    auto p = tokens::verify_access(std::string_view(header).substr(7));
    if (!p) {
        return std::unexpected(web::api::error(web::status::unauthorized, "unauthorized"));
    }
    return p;
}

} // namespace web::auth::http_detail
