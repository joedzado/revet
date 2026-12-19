#pragma once

// Helpers shared by the auth JSON endpoints (magic_http, passkeys_http).

#include <expected>
#include <optional>
#include <string>
#include <string_view>

#include "../web.hpp"
#include "tokens.hpp"

namespace web::auth::http_detail {

inline auto json_response(std::string body, web::Status status = web::status::ok) -> web::Response {
    return web::Response{.body = std::move(body), .content_type = "application/json", .status = status};
}

// Cuts s to at most max_bytes without splitting a UTF-8 sequence.
inline void truncate_utf8(std::string& s, std::size_t max_bytes) {
    if (s.size() <= max_bytes) {
        return;
    }
    std::size_t n = max_bytes;
    while (n > 0 && (static_cast<unsigned char>(s.at(n)) & 0xC0U) == 0x80U) {
        --n;
    }
    s.resize(n);
}

// No Authorization header: nullopt, fine. One that is not a Bearer token that verifies: a 401,
// never a quiet downgrade to anonymous.
inline auto optional_user(const web::Request& req) -> std::expected<std::optional<tokens::Principal>, web::Response> {
    const auto header = req.headers.get_view("authorization");
    if (header.empty()) {
        return std::optional<tokens::Principal>{};
    }
    if (header.size() < 7 || !web::detail::ascii_iequals(header.substr(0, 7), "bearer ")) {
        return std::unexpected(web::api::error(web::status::unauthorized, "unauthorized"));
    }
    auto p = tokens::verify_access(header.substr(7));
    if (!p) {
        return std::unexpected(web::api::error(web::status::unauthorized, "unauthorized"));
    }
    return p;
}

} // namespace web::auth::http_detail
