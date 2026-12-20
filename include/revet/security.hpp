#pragma once
// Baseline security headers and optional per-request nonce CSP middleware.
//
//   web::use(web::security::middleware());
//   web::use(web::security::middleware({.strict_csp = true}));
//   // Inside a route/layout:
//   html::standard_head({.title = "Home", .nonce = web::security::current_nonce()});

#include "web.hpp"

#include "html.hpp"

#include <algorithm>
#include <arpa/inet.h>
#include <array>
#include <cctype>
#include <cstdint>
#include <format>
#include <sodium.h>
#include <string>
#include <string_view>

namespace web::security {

struct Options {
    std::string_view frame_ancestors = "'none'";
    std::string_view referrer_policy = "strict-origin-when-cross-origin";
    std::string_view coop = "same-origin-allow-popups";
    std::string_view corp = "same-origin";
    std::string_view permissions_policy = "camera=(), microphone=(), geolocation=()";
    bool strict_csp = false;
    long hsts_max_age = 0; // seconds; 0 disables HSTS (safe for plain-HTTP localhost dev)
};

namespace detail {
inline auto nonce_slot() -> std::string& {
    return html::detail::csp_nonce();
}

inline auto generate_nonce() -> std::string {
    (void)sodium_init();
    std::array<unsigned char, 16> raw{};
    randombytes_buf(raw.data(), raw.size());
    std::array<char, 32> b64{};
    sodium_bin2base64(b64.data(), b64.size(), raw.data(), raw.size(), sodium_base64_VARIANT_ORIGINAL);
    return {b64.data()};
}

// Allocation-free (runs ~7 times per response): defers to the framework's ASCII case-insensitive scan.
inline auto has_header_ci(const ParamMap& headers, std::string_view key) -> bool {
    return web::detail::has_header_ci(headers, key);
}

inline void set_if_missing(ParamMap& headers, std::string_view key, std::string_view value) {
    if (!value.empty() && !has_header_ci(headers, key)) {
        headers[key] = value;
    }
}
} // namespace detail

// Returns the CSP nonce generated for the current request (empty when strict_csp is off).
inline auto current_nonce() -> std::string_view {
    return detail::nonce_slot();
}

inline auto middleware(Options opts = {}) -> Middleware {
    const std::string referrer_policy(opts.referrer_policy);
    const std::string coop(opts.coop);
    const std::string corp(opts.corp);
    const std::string permissions_policy(opts.permissions_policy);
    const std::string frame_ancestors(opts.frame_ancestors);
    const bool strict_csp = opts.strict_csp;
    const std::string frame_csp =
        frame_ancestors.empty() ? std::string{} : std::format("frame-ancestors {}", frame_ancestors);
    const std::string hsts =
        opts.hsts_max_age > 0 ? std::format("max-age={}; includeSubDomains", opts.hsts_max_age) : std::string{};
    return [referrer_policy, coop, corp, permissions_policy, frame_ancestors, strict_csp, frame_csp,
            hsts](const Request&, const Next& next) -> Response {
        auto& slot = detail::nonce_slot();
        struct NonceGuard {
            std::string& s;
            ~NonceGuard() {
                s.clear();
            }
        } const nonce_guard{slot};
        slot = strict_csp ? detail::generate_nonce() : std::string{};

        Response resp = next();
        // Room for the headers below up front: inserting them one by one would regrow both of the
        // flat_map's vectors several times per response.
        {
            auto conts = std::move(resp.headers.data).extract();
            conts.keys.reserve(conts.keys.size() + 8);
            conts.values.reserve(conts.values.size() + 8);
            resp.headers.data.replace(std::move(conts.keys), std::move(conts.values));
        }

        detail::set_if_missing(resp.headers, "X-Content-Type-Options", "nosniff");
        detail::set_if_missing(resp.headers, "Referrer-Policy", referrer_policy);
        detail::set_if_missing(resp.headers, "Cross-Origin-Opener-Policy", coop);
        detail::set_if_missing(resp.headers, "Cross-Origin-Resource-Policy", corp);
        detail::set_if_missing(resp.headers, "Permissions-Policy", permissions_policy);

        if (frame_ancestors == "'none'") {
            detail::set_if_missing(resp.headers, "X-Frame-Options", "DENY");
        } else if (frame_ancestors == "'self'") {
            detail::set_if_missing(resp.headers, "X-Frame-Options", "SAMEORIGIN");
        }

        if (!detail::has_header_ci(resp.headers, "Content-Security-Policy")) {
            if (strict_csp) {
                std::string csp = std::format(
                    "script-src 'nonce-{}' 'strict-dynamic' 'report-sample'; object-src 'none'; base-uri 'none'", slot);
                if (!frame_ancestors.empty()) {
                    csp += std::format("; frame-ancestors {}", frame_ancestors);
                }
                resp.headers["Content-Security-Policy"] = std::move(csp);
            } else if (!frame_csp.empty()) {
                resp.headers["Content-Security-Policy"] = frame_csp;
            }
        }

        if (!hsts.empty()) {
            detail::set_if_missing(resp.headers, "Strict-Transport-Security", hsts);
        }

        return resp;
    };
}

namespace detail {

[[nodiscard]] inline auto is_private_ipv4(uint32_t host_order) noexcept -> bool {
    const auto a = static_cast<uint8_t>((host_order >> 24U) & 0xFFU);
    const auto b = static_cast<uint8_t>((host_order >> 16U) & 0xFFU);
    const auto c = static_cast<uint8_t>((host_order >> 8U) & 0xFFU);
    if (a == 0 || a == 10 || a == 127 || a >= 224) {
        return true;
    }
    if (a == 100 && b >= 64 && b <= 127) {
        return true;
    }
    if (a == 169 && b == 254) {
        return true;
    }
    if (a == 172 && b >= 16 && b <= 31) {
        return true;
    }
    if (a == 192 && (b == 168 || (b == 0 && (c == 0 || c == 2)))) {
        return true;
    }
    if (a == 198 && (b == 18 || b == 19 || (b == 51 && c == 100))) {
        return true;
    }
    return a == 203 && b == 0 && c == 113;
}

[[nodiscard]] inline auto is_private_ipv6(const in6_addr& addr) noexcept -> bool {
    const auto* b = addr.s6_addr;
    bool zero_12 = true;
    for (int i = 0; i < 12; ++i) {
        if (b[i] != 0) {
            zero_12 = false;
            break;
        }
    }
    if (zero_12) {
        return true; // ::/96 (includes ::, ::1, and deprecated IPv4-compatible addresses)
    }
    if ((b[0] & 0xFEU) == 0xFCU || b[0] == 0xFFU) {
        return true;
    }
    if (b[0] == 0xFEU && (b[1] & 0xC0U) == 0x80U) {
        return true;
    }
    if (b[0] == 0x20U && b[1] == 0x02U) {
        return true; // 2002::/16 (6to4)
    }
    if (b[0] == 0x20U && b[1] == 0x01U && b[2] == 0x00U && b[3] == 0x00U) {
        return true; // 2001::/32 (Teredo)
    }
    if (b[0] == 0x01U && b[1] == 0x00U && b[2] == 0 && b[3] == 0 && b[4] == 0 && b[5] == 0 && b[6] == 0 && b[7] == 0) {
        return true; // 100::/64 (RFC 6666 discard-only)
    }
    // 64:ff9b:1::/48 (RFC 8215 NAT64 local-use)
    if (b[0] == 0x00U && b[1] == 0x64U && b[2] == 0xFFU && b[3] == 0x9BU && b[4] == 0x00U && b[5] == 0x01U) {
        return true;
    }
    // 64:ff9b::/96 (NAT64 well-known prefix)
    if (b[0] == 0x00U && b[1] == 0x64U && b[2] == 0xFFU && b[3] == 0x9BU) {
        bool nat64 = true;
        for (int i = 4; i < 12; ++i) {
            if (b[i] != 0) {
                nat64 = false;
                break;
            }
        }
        if (nat64) {
            const uint32_t v4 = (static_cast<uint32_t>(b[12]) << 24U) | (static_cast<uint32_t>(b[13]) << 16U) |
                                (static_cast<uint32_t>(b[14]) << 8U) | static_cast<uint32_t>(b[15]);
            return is_private_ipv4(v4);
        }
    }
    bool zero_8 = true;
    for (int i = 0; i < 8; ++i) {
        if (b[i] != 0) {
            zero_8 = false;
            break;
        }
    }
    // ::ffff:0:0:0/96 (IPv4-translated) and ::ffff:0:0/96 (IPv4-mapped)
    if (zero_8 && ((b[8] == 0xFFU && b[9] == 0xFFU && b[10] == 0 && b[11] == 0) ||
                   (b[8] == 0 && b[9] == 0 && b[10] == 0xFFU && b[11] == 0xFFU))) {
        const uint32_t v4 = (static_cast<uint32_t>(b[12]) << 24U) | (static_cast<uint32_t>(b[13]) << 16U) |
                            (static_cast<uint32_t>(b[14]) << 8U) | static_cast<uint32_t>(b[15]);
        return is_private_ipv4(v4);
    }
    return false;
}

} // namespace detail

// SSRF guard for user-supplied outbound HTTP/webhook URLs.
[[nodiscard]] inline auto is_safe_outbound_url(std::string_view url, bool allow_private = false) -> bool {
    if (url.size() < 10 || url.size() > 2048) {
        return false;
    }
    for (const unsigned char c : url) {
        if (c <= 0x20U || c == 0x7FU) {
            return false;
        }
    }
    std::string_view rest;
    if (url.starts_with("https://")) {
        rest = url.substr(8);
    } else if (url.starts_with("http://")) {
        rest = url.substr(7);
    } else {
        return false;
    }
    const auto end_auth = rest.find_first_of("/?#\\");
    if (rest.contains('\\')) {
        return false;
    }
    const std::string_view authority = end_auth == std::string_view::npos ? rest : rest.substr(0, end_auth);
    if (authority.empty() || authority.contains('@')) {
        return false;
    }
    std::string_view host;
    if (authority.front() == '[') {
        const auto close = authority.find(']');
        if (close == std::string_view::npos || close <= 1) {
            return false;
        }
        host = authority.substr(1, close - 1);
        if (host.contains('%')) {
            return false; // reject IPv6 zone IDs
        }
    } else {
        const auto colon = authority.rfind(':');
        host = colon == std::string_view::npos ? authority : authority.substr(0, colon);
    }
    if (host.empty() || host.contains('%')) {
        return false;
    }
    if (allow_private) {
        return true;
    }
    std::string lower(host);
    for (char& c : lower) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    while (!lower.empty() && lower.back() == '.') {
        lower.pop_back();
    }
    if (lower.empty() || lower == "localhost" || lower.ends_with(".localhost") || lower.ends_with(".local") ||
        lower.ends_with(".internal")) {
        return false;
    }
    in_addr v4{};
    if (::inet_pton(AF_INET, lower.c_str(), &v4) == 1 || ::inet_aton(lower.c_str(), &v4) == 1) {
        return !detail::is_private_ipv4(ntohl(v4.s_addr));
    }
    in6_addr v6{};
    if (::inet_pton(AF_INET6, lower.c_str(), &v6) == 1) {
        return !detail::is_private_ipv6(v6);
    }
    return true;
}

} // namespace web::security
