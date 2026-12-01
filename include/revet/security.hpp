#pragma once
// Baseline security headers and optional per-request nonce CSP middleware.
//
//   web::use(web::security::middleware());
//   web::use(web::security::middleware({.strict_csp = true}));
//   // Inside a route/layout:
//   html::standard_head({.title = "Home", .nonce = web::security::current_nonce()});

#include "web.hpp"

#include <array>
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
    thread_local std::string nonce;
    return nonce;
}

inline auto generate_nonce() -> std::string {
    (void)sodium_init();
    std::array<unsigned char, 16> raw{};
    randombytes_buf(raw.data(), raw.size());
    std::array<char, 32> b64{};
    sodium_bin2base64(b64.data(), b64.size(), raw.data(), raw.size(), sodium_base64_VARIANT_ORIGINAL);
    return std::string(b64.data());
}

inline auto has_header_ci(const ParamMap& headers, std::string_view key) -> bool {
    const std::string want = ws::detail::lower(key);
    for (const auto& [k, _] : headers.data) {
        if (ws::detail::lower(k) == want) {
            return true;
        }
    }
    return false;
}

inline void set_if_missing(ParamMap& headers, std::string_view key, std::string_view value) {
    if (!value.empty() && !has_header_ci(headers, key)) {
        headers[std::string(key)] = std::string(value);
    }
}
} // namespace detail

// Returns the CSP nonce generated for the current request (empty when strict_csp is off).
inline auto current_nonce() -> std::string_view {
    return detail::nonce_slot();
}

inline auto middleware(Options opts = {}) -> Middleware {
    return [opts](const Request&, const Next& next) -> Response {
        auto& slot = detail::nonce_slot();
        slot = opts.strict_csp ? detail::generate_nonce() : std::string{};

        Response resp = next();

        detail::set_if_missing(resp.headers, "X-Content-Type-Options", "nosniff");
        detail::set_if_missing(resp.headers, "Referrer-Policy", opts.referrer_policy);
        detail::set_if_missing(resp.headers, "Cross-Origin-Opener-Policy", opts.coop);
        detail::set_if_missing(resp.headers, "Cross-Origin-Resource-Policy", opts.corp);
        detail::set_if_missing(resp.headers, "Permissions-Policy", opts.permissions_policy);

        if (opts.frame_ancestors == "'none'") {
            detail::set_if_missing(resp.headers, "X-Frame-Options", "DENY");
        } else if (opts.frame_ancestors == "'self'") {
            detail::set_if_missing(resp.headers, "X-Frame-Options", "SAMEORIGIN");
        }

        if (!detail::has_header_ci(resp.headers, "Content-Security-Policy")) {
            if (opts.strict_csp) {
                std::string csp = std::format(
                    "script-src 'nonce-{}' 'strict-dynamic' 'report-sample'; object-src 'none'; base-uri 'none'",
                    slot);
                if (!opts.frame_ancestors.empty()) {
                    csp += std::format("; frame-ancestors {}", opts.frame_ancestors);
                }
                resp.headers["Content-Security-Policy"] = std::move(csp);
            } else if (!opts.frame_ancestors.empty()) {
                resp.headers["Content-Security-Policy"] = std::format("frame-ancestors {}", opts.frame_ancestors);
            }
        }

        if (opts.hsts_max_age > 0) {
            detail::set_if_missing(resp.headers, "Strict-Transport-Security",
                                   std::format("max-age={}; includeSubDomains", opts.hsts_max_age));
        }

        slot.clear();
        return resp;
    };
}

} // namespace web::security
