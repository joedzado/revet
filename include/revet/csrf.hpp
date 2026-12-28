#pragma once

#include "html.hpp"
#include "web.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <string>
#include <vector>

#include "crypto.hpp"

namespace web::csrf {

static constexpr std::string_view k_field_name = "csrf_token";
static constexpr std::string_view k_cookie_name = "_csrf";
static constexpr std::string_view k_header_name = "x-csrf-token";
static constexpr std::string_view k_domain_prefix = "csrf:";

inline auto generate_token() -> std::string {
    web::crypto::init();
    std::array<unsigned char, 32> buf{};
    randombytes_buf(buf.data(), buf.size());
    std::array<char, 65> hex{};
    sodium_bin2hex(hex.data(), hex.size(), buf.data(), buf.size());
    return std::string(hex.data(), 64);
}

inline auto seal_cookie(std::string_view raw_token) -> std::string {
    if (raw_token.size() <= 120) {
        std::array<char, 128> buf{};
        std::memcpy(buf.data(), k_domain_prefix.data(), k_domain_prefix.size());
        if (!raw_token.empty()) {
            // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
            std::memcpy(buf.data() + k_domain_prefix.size(), raw_token.data(), raw_token.size());
        }
        auto sealed = web::crypto::encrypt(std::string_view(buf.data(), k_domain_prefix.size() + raw_token.size()));
        sodium_memzero(buf.data(), buf.size());
        return sealed;
    }
    std::string payload;
    payload.reserve(k_domain_prefix.size() + raw_token.size());
    payload += k_domain_prefix;
    payload += raw_token;
    auto sealed = web::crypto::encrypt(payload);
    sodium_memzero(payload.data(), payload.size());
    return sealed;
}

// Recover the plaintext CSRF token from an encrypted cookie value. Returns
// "" if decryption fails — which is exactly what we want a subdomain
// attacker, who lacks REVET_COOKIE_KEY, to see when they try to forge a
// cookie. The decryption is AEAD (XChaCha20-Poly1305) so tampering also
// fails closed.
inline auto unseal_cookie(std::string_view sealed) -> std::string {
    if (sealed.empty()) {
        return "";
    }
    std::string plain = web::crypto::decrypt(sealed);
    if (plain.empty()) {
        return "";
    }
    if (plain.starts_with(k_domain_prefix)) {
        const std::string_view tok = std::string_view(plain).substr(k_domain_prefix.size());
        if (tok.size() != 64 ||
            !std::ranges::all_of(tok, [](unsigned char c) -> bool { return std::isxdigit(c) != 0; })) {
            return "";
        }
        plain.erase(0, k_domain_prefix.size());
        return plain;
    }
    // Backwards compatibility for legacy unprefixed tokens (e.g. unit tests);
    // still rejects structured/packed state cookies containing delimiters or control chars.
    if (!std::ranges::all_of(plain,
                             [](unsigned char c) -> bool { return std::isalnum(c) != 0 || c == '-' || c == '_'; })) {
        return "";
    }
    return plain;
}

namespace detail {
// unseal_cookie() is an AEAD open on every request through the middleware. Once web::listen has
// frozen the key, a given sealed cookie always opens to the same token, so each thread keeps the
// last few it opened. Entries are matched with a constant-time compare, and only cookies that
// opened are kept. Before the key is frozen (tests, tools) nothing is cached.
inline auto unseal_cookie_cached(std::string_view sealed) -> std::string {
    if (sealed.empty() || sealed.size() > 256 ||
        !web::crypto::detail::frozen_key().set.load(std::memory_order_acquire)) {
        return unseal_cookie(sealed);
    }
    struct Entry {
        std::string sealed;
        std::string raw;
    };
    thread_local std::array<Entry, 4> cache{};
    thread_local std::size_t next = 0;
    for (const auto& e : cache) {
        if (e.sealed.size() == sealed.size() && web::crypto::secure_eq(e.sealed, sealed)) {
            return e.raw;
        }
    }
    std::string raw = unseal_cookie(sealed);
    if (!raw.empty()) {
        auto& e = cache.at(next++ % cache.size());
        e.sealed.assign(sealed);
        e.raw = raw;
    }
    return raw;
}
} // namespace detail

struct CsrfToken {
    std::string value;
};

// Read from thread_local ctx. May return "" if called from a coroutine that resumed
// on a different I/O thread — use token_from(req) in that case.
inline auto current_token() -> std::string {
    auto& ctx = Context::current();
    if (ctx.states.contains(typeid(CsrfToken))) {
        return std::any_cast<CsrfToken>(ctx.states.at(typeid(CsrfToken))).value;
    }
    return "";
}

// Safe version: prefers req's per-request token first (immune to async coroutine thread switches),
// then thread_local ctx, then falls back to unsealing the incoming request cookie.
// Use this inside async handlers or layouts called from coroutines.
inline auto token_from(const Request& req) -> std::string {
    if (!req.csrf_token.empty()) {
        return req.csrf_token;
    }
    auto tok = current_token();
    if (!tok.empty()) {
        return tok;
    }
    return detail::unseal_cookie_cached(req.cookies.get_view(k_cookie_name));
}

inline auto field(const Request& req) -> html::Node {
    return html::input{html::attr.type("hidden"), html::attr.name(k_field_name), html::attr.value(token_from(req))};
}

// hx-headers attribute that injects the CSRF token into every htmx request on an element.
// Drop onto <body> to cover the whole page: html::body{ web::csrf::htmx_headers(req), ... }
inline auto htmx_headers(const Request& req) -> html::Node {
    const auto tok = token_from(req);
    if (tok.empty()) {
        return html::Node{};
    }
    return html::attr("hx-headers", std::format(R"({{"{}":"{}"}})", k_header_name, tok));
}

// True when the browser says another site sent the request. The token alone cannot tell: a sibling subdomain can
// set this site's cookies, so it can plant a cookie and token it was given itself.
// Browsers send Sec-Fetch-Site on HTTPS and localhost, and Origin on every form post. "null" is let through to the
// token check: a page with Referrer-Policy: no-referrer sends it for its own forms.
inline auto from_another_site(const Request& req) -> bool {
    if (const auto site = req.headers.get_view("sec-fetch-site"); !site.empty()) {
        return site != "same-origin" && site != "none";
    }
    return req.headers.get_view("origin") != "null" && !ws_origin_allowed(req);
}

// Middleware that ensures a CSRF token exists in cookies and validates it
// for state-changing requests.
//
// Cookie format: AEAD("csrf:" + raw_token). The raw token is what's emitted into
// forms / hx-headers; the cookie holds the sealed (encrypted+authenticated)
// version. This means:
//   - A subdomain attacker without REVET_COOKIE_KEY can't forge a valid
//     cookie, defeating the classic double-submit-cookie subdomain bypass.
//   - Tampering with the cookie ciphertext fails AEAD verification → 403.
//   - The compare against the form/header is constant-time.
//
// /api/* routes are exempt: they authenticate with a token in a header (api_guards()), which a
// browser never attaches on its own, so a forged cross-site request carries nothing to abuse.
// Do not authenticate /api/* routes with cookies.
inline auto middleware(const Request& req, const Next& next) -> Response {
    if (req.path.path == "/api" || req.path.path.starts_with("/api/")) {
        return next();
    }
    if ((req.method == Method::GET || req.method == Method::HEAD) &&
        (req.path.path.starts_with("/_revet/") || req.path.path.starts_with("/_app/"))) {
        return next();
    }
    const std::string_view sealed_in = req.cookies.get_view(k_cookie_name);
    std::string raw_token = detail::unseal_cookie_cached(sealed_in);
    const bool need_rotate = raw_token.empty();

    if (need_rotate) {
        raw_token = generate_token();
    }

    // Store the *raw* token in context and on the request (so async handlers
    // that resume on another I/O thread can still read a freshly minted token).
    // The local is moved into the context; a freshly minted token is kept for the cookie below.
    const std::string minted = need_rotate ? raw_token : std::string{};
    req.csrf_token = raw_token;
    auto& ctx = Context::current();
    ctx.states[typeid(CsrfToken)] = CsrfToken{.value = std::move(raw_token)};
    const std::string_view token = req.csrf_token;

    // Validate for state-changing methods.
    if (req.method == Method::POST || req.method == Method::PUT || req.method == Method::PATCH ||
        req.method == Method::DEL) {
        std::string_view provided = req.form.get_view(k_field_name);
        if (provided.empty()) {
            provided = req.headers.get_view(k_header_name);
        }

        // Three conditions to reject:
        //  1. We had no valid sealed cookie to begin with (need_rotate).
        //     The client could not possibly know a fresh-this-request token,
        //     so this is always a forgery.
        //  2. Provided token doesn't equal the unsealed raw token,
        //     constant-time compared.
        //  3. The request came from another site.
        if (need_rotate || provided.empty() || !web::crypto::secure_eq(provided, token) ||
            from_another_site(req)) {
            log::warn("CSRF: refused {}", std::string(req.path));
            Response resp = to_response(std::string(status::forbidden.text));
            resp.status = status::forbidden;
            return resp;
        }
    }

    Response resp = next();

    // Set (or refresh) the sealed cookie if we minted a new token or the
    // existing cookie was unparseable.
    if (need_rotate) {
        resp.cookies[k_cookie_name] = seal_cookie(minted);
    }

    return resp;
}

} // namespace web::csrf
