#pragma once

#include "web.hpp"

#include "html.hpp"

#include <algorithm>
#include <any>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <system_error>
#include <typeindex>
#include <utility>

#include "auth/api_keys.hpp"
#include "csrf.hpp"
#include "rate_limit.hpp"

// Request-scoped user identity, reverse-proxy/API-key middleware guards, and
// isolated per-user data directories.
namespace web::user {

inline constexpr std::size_t k_max_id_len = 64;

namespace detail {

struct CurrentUserKey {};

[[nodiscard]] constexpr auto is_lower_alnum(char c) noexcept -> bool {
    return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
}

[[nodiscard]] constexpr auto is_id_char(char c) noexcept -> bool {
    return is_lower_alnum(c) || c == '.' || c == '_' || c == '-';
}

[[nodiscard]] constexpr auto trim_ascii_ws(std::string_view s) noexcept -> std::string_view {
    const auto is_ws = [](char c) noexcept -> bool {
        return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\v' || c == '\f';
    };
    while (!s.empty() && is_ws(s.front())) {
        s.remove_prefix(1);
    }
    while (!s.empty() && is_ws(s.back())) {
        s.remove_suffix(1);
    }
    return s;
}

[[nodiscard]] inline auto ascii_lower(std::string_view s) -> std::string {
    std::string out;
    out.reserve(s.size());
    for (const char c : s) {
        if (c >= 'A' && c <= 'Z') {
            out.push_back(static_cast<char>(c - 'A' + 'a'));
        } else {
            out.push_back(c);
        }
    }
    return out;
}

[[nodiscard]] constexpr auto is_ipv4_loopback(std::string_view s) noexcept -> bool {
    if (s.empty()) {
        return false;
    }
    int parts = 0;
    int first_octet = -1;
    int value = 0;
    int digits = 0;
    bool leading_zero = false;
    for (const char ch : s) {
        if (ch == '.') {
            if (digits == 0 || parts == 3) {
                return false;
            }
            if (parts == 0) {
                first_octet = value;
            }
            ++parts;
            value = 0;
            digits = 0;
            leading_zero = false;
            continue;
        }
        if (ch < '0' || ch > '9') {
            return false;
        }
        if (digits == 1 && leading_zero) {
            return false;
        }
        if (digits == 0 && ch == '0') {
            leading_zero = true;
        }
        value = (value * 10) + (ch - '0');
        ++digits;
        if (digits > 3 || value > 255) {
            return false;
        }
    }
    return parts == 3 && digits > 0 && first_octet == 127;
}

[[nodiscard]] inline auto is_api_path(const Request& req) noexcept -> bool {
    return req.path.path.starts_with("/api/");
}

[[nodiscard]] inline auto default_unauthenticated(const Request& req) -> Response {
    if (is_api_path(req)) {
        return api::error(status::unauthorized, "unauthorized");
    }
    return {.body = "Unauthorized", .content_type = "text/plain; charset=utf-8", .status = status::unauthorized};
}

[[nodiscard]] inline auto default_forbidden(const Request& req) -> Response {
    if (is_api_path(req)) {
        return api::error(status::forbidden, "forbidden");
    }
    return {.body = "Forbidden", .content_type = "text/plain; charset=utf-8", .status = status::forbidden};
}

[[nodiscard]] inline auto default_bad_request(const Request& req, std::string_view msg) -> Response {
    if (is_api_path(req)) {
        return api::error(status::bad_request, msg);
    }
    return {.body = std::string(msg), .content_type = "text/plain; charset=utf-8", .status = status::bad_request};
}

[[nodiscard]] inline auto api_key_owner() -> std::optional<std::string_view> {
    const auto& states = Context::current().states;
    if (states.empty()) {
        return std::nullopt;
    }
    const auto it = states.find(std::type_index(typeid(web::detail::PrincipalKey<auth::api_keys::Key>)));
    if (it == states.end()) {
        return std::nullopt;
    }
    const auto* key = std::any_cast<auth::api_keys::Key>(&it->second);
    if (key == nullptr || key->owner.empty()) {
        return std::nullopt;
    }
    return std::string_view(key->owner);
}

struct AlreadyValidated {};

} // namespace detail

// Strict lowercase ASCII user id suitable as a path segment across case-sensitive
// and case-insensitive filesystems.
// Rules: 1..64 chars, [a-z0-9._-], starts/ends with [a-z0-9], no "..".
[[nodiscard]] inline auto is_valid_id(std::string_view id) noexcept -> bool {
    if (id.empty() || id.size() > k_max_id_len) {
        return false;
    }
    if (!detail::is_lower_alnum(id.front()) || !detail::is_lower_alnum(id.back())) {
        return false;
    }
    if (id.contains("..")) {
        return false;
    }
    return std::ranges::all_of(id, detail::is_id_char);
}

namespace detail {

[[nodiscard]] inline auto resolve_owner_view(std::string_view spec) -> std::string_view {
    if (spec.empty()) {
        return {};
    }
    std::string_view resolved;
    if (spec.starts_with("env:")) {
        const std::string_view var = spec.substr(4);
        if (var.empty()) {
            return {};
        }
        const char* val = nullptr;
        if (var.size() < 128) {
            std::array<char, 128> buf{};
            std::memcpy(buf.data(), var.data(), var.size());
            val = std::getenv(buf.data());
        } else {
            const std::string owned(var);
            val = std::getenv(owned.c_str());
        }
        if (val == nullptr || *val == '\0') {
            return {};
        }
        resolved = val;
    } else {
        resolved = spec;
    }
    if (!is_valid_id(resolved)) {
        throw std::invalid_argument("web::user: invalid owner id");
    }
    return resolved;
}

} // namespace detail

// Resolves an owner spec ("" | "env:VAR" | literal user id).
// Empty/unset specs return ""; non-empty invalid ids throw std::invalid_argument.
[[nodiscard]] inline auto resolve_owner(std::string_view spec) -> std::string {
    return std::string(detail::resolve_owner_view(spec));
}

namespace detail {

[[gnu::noinline]] [[nodiscard]] constexpr auto is_ipv6_loopback_slow(std::string_view ip) noexcept -> bool {
    // Parse RFC 4291 IPv6 text into 8 16-bit words without libc inet_pton.
    // NOLINTBEGIN(cppcoreguidelines-pro-bounds-avoid-unchecked-container-access,cppcoreguidelines-pro-bounds-constant-array-index)
    std::array<std::uint16_t, 8> words{};
    std::size_t count = 0;
    int compress_at = -1;
    std::size_t i = 0;
    const std::size_t n = ip.size();
    if (n < 2) {
        return false;
    }
    if (ip[0] == ':') {
        if (ip[1] != ':') {
            return false;
        }
        compress_at = 0;
        i = 2;
    }
    while (i < n) {
        if (count == 8) {
            return false;
        }
        const std::size_t group_start = i;
        std::uint32_t val = 0;
        int hex_digits = 0;
        bool saw_dot = false;
        while (i < n && ip[i] != ':') {
            const char c = ip[i];
            if (c == '.') {
                saw_dot = true;
                break;
            }
            std::uint32_t d = 0;
            if (c >= '0' && c <= '9') {
                d = static_cast<std::uint32_t>(c - '0');
            } else if (c >= 'a' && c <= 'f') {
                d = static_cast<std::uint32_t>(c - 'a' + 10);
            } else if (c >= 'A' && c <= 'F') {
                d = static_cast<std::uint32_t>(c - 'A' + 10);
            } else {
                return false;
            }
            val = (val << 4U) | d;
            if (++hex_digits > 4) {
                return false;
            }
            ++i;
        }
        if (saw_dot) {
            if (count > 6) {
                return false;
            }
            std::string_view tail = ip;
            tail.remove_prefix(group_start);
            if (!is_ipv4_loopback(tail)) {
                return false;
            }
            words[count++] = 0x7F00U;
            words[count++] = 0x0001U;
            i = n;
            break;
        }
        if (hex_digits == 0) {
            return false;
        }
        words[count++] = static_cast<std::uint16_t>(val);
        if (i == n) {
            break;
        }
        ++i;
        if (i == n) {
            return false;
        }
        if (ip[i] == ':') {
            if (compress_at != -1) {
                return false;
            }
            compress_at = static_cast<int>(count);
            ++i;
            if (i == n) {
                break;
            }
        }
    }
    if (compress_at != -1) {
        if (count >= 8) {
            return false;
        }
        const std::size_t zeros = 8 - count;
        const auto tail_len = static_cast<std::size_t>(static_cast<int>(count) - compress_at);
        for (std::size_t k = tail_len; k > 0; --k) {
            const std::size_t src = static_cast<std::size_t>(compress_at) + k - 1;
            words[src + zeros] = words[src];
        }
        for (std::size_t k = 0; k < zeros; ++k) {
            words[static_cast<std::size_t>(compress_at) + k] = 0;
        }
    } else if (count != 8) {
        return false;
    }
    if (std::get<0>(words) != 0 || std::get<1>(words) != 0 || std::get<2>(words) != 0 || std::get<3>(words) != 0 ||
        std::get<4>(words) != 0) {
        return false;
    }
    if (std::get<5>(words) == 0 && std::get<6>(words) == 0 && std::get<7>(words) == 1) {
        return true;
    }
    return std::get<5>(words) == 0xFFFFU && (std::get<6>(words) >> 8U) == 127U;
    // NOLINTEND(cppcoreguidelines-pro-bounds-avoid-unchecked-container-access,cppcoreguidelines-pro-bounds-constant-array-index)
}

} // namespace detail

// True for IPv4 127.0.0.0/8, IPv6 ::1 (and expanded forms), and IPv4-mapped
// IPv6 ::ffff:127.0.0.0/8 (case-insensitive). Optional [...] brackets are stripped.
[[nodiscard]] inline auto is_loopback_ip(std::string_view ip) noexcept -> bool {
    if (ip == "127.0.0.1" || ip == "::1") {
        return true;
    }
    if (ip.size() >= 2 && ip.front() == '[' && ip.back() == ']') {
        ip.remove_prefix(1);
        ip.remove_suffix(1);
        if (ip == "127.0.0.1" || ip == "::1") {
            return true;
        }
    }
    if (ip.empty() || ip.contains('\0')) {
        return false;
    }
    const char first = ip.front();
    if (first == '1') {
        return ip.size() >= 7 && ip.starts_with("127.") && detail::is_ipv4_loopback(ip);
    }
    if (first != ':' && first != '0') {
        return false;
    }
    if (ip.size() > 7 && first == ':') {
        std::string_view prefix = ip;
        prefix.remove_suffix(ip.size() - 7);
        std::string_view rest = ip;
        rest.remove_prefix(7);
        if (web::detail::ascii_iequals(prefix, "::ffff:") && detail::is_ipv4_loopback(rest)) {
            return true;
        }
    }
    return detail::is_ipv6_loopback_slow(ip);
}

// Returns the authenticated user id for the current request, or std::nullopt.
[[nodiscard]] inline auto current_opt() noexcept -> std::optional<std::string_view> {
    const auto& u = Context::current().user;
    if (u.empty()) {
        return std::nullopt;
    }
    return std::string_view(u);
}

// Returns the authenticated user id for the current request, or throws std::runtime_error.
[[nodiscard]] inline auto current() -> std::string_view {
    const auto& u = Context::current().user;
    if (!u.empty()) {
        return u;
    }
    throw std::runtime_error("web::user: no authenticated user in request context");
}

// RAII guard installing a validated user id for the current scope and restoring
// the previous user (if any) on destruction.
class ScopedUser {
public:
    explicit ScopedUser(std::string user_id) {
        if (!is_valid_id(user_id)) {
            throw std::invalid_argument("web::user: invalid user id");
        }
        auto& active = Context::current().user;
        prev_ = std::move(active);
        active = std::move(user_id);
    }

    ScopedUser(std::string_view user_id, detail::AlreadyValidated /*tag*/) {
        auto& active = Context::current().user;
        prev_ = std::move(active);
        active.assign(user_id.data(), user_id.size());
    }

    ~ScopedUser() noexcept {
        Context::current().user = std::move(prev_);
    }

    ScopedUser(const ScopedUser&) = delete;
    auto operator=(const ScopedUser&) -> ScopedUser& = delete;
    ScopedUser(ScopedUser&&) = delete;
    auto operator=(ScopedUser&&) -> ScopedUser& = delete;

private:
    std::string prev_;
};

struct Options {
    std::string header = "remote-user";
    bool trust_loopback = true;
    bool trust_configured_proxies = true;
    bool allow_empty_peer_for_tests = false;
    bool accept_api_key_owner = true;
    std::function<std::optional<std::string>(const Request&)> resolver;
    std::function<Response(const Request&)> on_unauthenticated;
};

namespace detail {

[[nodiscard]] inline auto is_peer_trusted(const Request& req, const Options& opts) -> bool {
    if (req.peer_ip.empty()) {
        return opts.allow_empty_peer_for_tests;
    }
    if (opts.trust_loopback && is_loopback_ip(req.peer_ip)) {
        return true;
    }
    return opts.trust_configured_proxies && rate_limit::trusted_proxies().contains(req.peer_ip);
}

enum class ResolveStatus : std::uint8_t { already_set, resolved, none, invalid };

struct ResolveResult {
    ResolveStatus status = ResolveStatus::none;
    std::string_view user_view;
    std::string owned_user;
    std::string_view error;

    [[nodiscard]] auto view() const noexcept -> std::string_view {
        return owned_user.empty() ? user_view : std::string_view(owned_user);
    }
};

[[nodiscard]] inline auto dev_cookie_user(const Request& req) -> std::optional<std::string_view>;

[[nodiscard]] inline auto resolve_from_request(const Request& req, const Options& opts, std::string_view lower_header)
    -> ResolveResult {
    if (!Context::current().user.empty()) {
        return {.status = ResolveStatus::already_set};
    }
    if (const auto dev = dev_cookie_user(req)) {
        return {.status = ResolveStatus::resolved, .user_view = *dev};
    }
    if (opts.resolver) {
        if (auto val = opts.resolver(req); val && !val->empty()) {
            if (!is_valid_id(*val)) {
                return {.status = ResolveStatus::invalid, .error = "invalid user id"};
            }
            return {.status = ResolveStatus::resolved, .owned_user = std::move(*val)};
        }
    }
    if (opts.accept_api_key_owner) {
        if (const auto owner = api_key_owner()) {
            if (!is_valid_id(*owner)) {
                return {.status = ResolveStatus::invalid, .error = "invalid api key owner"};
            }
            return {.status = ResolveStatus::resolved, .user_view = *owner};
        }
    }
    if (!lower_header.empty() && is_peer_trusted(req, opts)) {
        if (const auto raw = req.headers.get_view(lower_header); !raw.empty()) {
            const auto trimmed = trim_ascii_ws(raw);
            if (!is_valid_id(trimmed)) {
                return {.status = ResolveStatus::invalid, .error = "invalid user header"};
            }
            return {.status = ResolveStatus::resolved, .user_view = trimmed};
        }
    }
    return {.status = ResolveStatus::none};
}

struct ViewResolveResult {
    ResolveStatus status = ResolveStatus::none;
    std::string_view user_view;
    std::string_view error;
};

[[nodiscard]] inline auto resolve_view_only(const Request& req, std::string_view lower_header, bool trust_loopback,
                                            bool trust_configured_proxies, bool allow_empty_peer_for_tests,
                                            bool accept_api_key_owner) -> ViewResolveResult {
    if (!Context::current().user.empty()) {
        return {.status = ResolveStatus::already_set};
    }
    if (const auto dev = dev_cookie_user(req)) {
        return {.status = ResolveStatus::resolved, .user_view = *dev};
    }
    if (accept_api_key_owner) {
        if (const auto owner = api_key_owner()) {
            if (!is_valid_id(*owner)) {
                return {.status = ResolveStatus::invalid, .error = "invalid api key owner"};
            }
            return {.status = ResolveStatus::resolved, .user_view = *owner};
        }
    }
    if (!lower_header.empty()) {
        const bool trusted = req.peer_ip.empty()
                                 ? allow_empty_peer_for_tests
                                 : ((trust_loopback && is_loopback_ip(req.peer_ip)) ||
                                    (trust_configured_proxies && rate_limit::trusted_proxies().contains(req.peer_ip)));
        if (trusted) {
            if (const auto raw = req.headers.get_view(lower_header); !raw.empty()) {
                const auto trimmed = trim_ascii_ws(raw);
                if (!is_valid_id(trimmed)) {
                    return {.status = ResolveStatus::invalid, .error = "invalid user header"};
                }
                return {.status = ResolveStatus::resolved, .user_view = trimmed};
            }
        }
    }
    return {.status = ResolveStatus::none};
}

} // namespace detail

// Resolves user identity if present and installs it in Context for the rest of
// the request. Allows anonymous requests through with no user set.
[[nodiscard]] inline auto identify(Options opts = {}) -> Middleware {
    std::string lower_header = detail::ascii_lower(opts.header);
    return [opts = std::move(opts), lower_header = std::move(lower_header)](const Request& req,
                                                                            const Next& next) -> Response {
        const auto res = detail::resolve_from_request(req, opts, lower_header);
        switch (res.status) {
            case detail::ResolveStatus::already_set:
            case detail::ResolveStatus::none:
                return next();
            case detail::ResolveStatus::invalid:
                return detail::default_bad_request(req, res.error);
            case detail::ResolveStatus::resolved: {
                const ScopedUser scope(res.view(), detail::AlreadyValidated{});
                return next();
            }
        }
        return next();
    };
}

// Like identify(), but rejects unauthenticated requests with on_unauthenticated
// or a default 401 (JSON for /api/*, plain text otherwise).
[[nodiscard]] inline auto require(Options opts = {}) -> Middleware {
    std::string lower_header = detail::ascii_lower(opts.header);
    if (!opts.resolver) {
        return [lower_header = std::move(lower_header), trust_loopback = opts.trust_loopback,
                trust_configured_proxies = opts.trust_configured_proxies,
                allow_empty_peer = opts.allow_empty_peer_for_tests, accept_api_key = opts.accept_api_key_owner,
                on_unauth = std::move(opts.on_unauthenticated)](const Request& req, const Next& next) -> Response {
            const auto res = detail::resolve_view_only(req, lower_header, trust_loopback, trust_configured_proxies,
                                                       allow_empty_peer, accept_api_key);
            switch (res.status) {
                case detail::ResolveStatus::already_set:
                    return next();
                case detail::ResolveStatus::invalid:
                    return detail::default_bad_request(req, res.error);
                case detail::ResolveStatus::none:
                    return on_unauth ? on_unauth(req) : detail::default_unauthenticated(req);
                case detail::ResolveStatus::resolved: {
                    const ScopedUser scope(res.user_view, detail::AlreadyValidated{});
                    return next();
                }
            }
            return detail::default_unauthenticated(req);
        };
    }
    return [opts = std::move(opts), lower_header = std::move(lower_header)](const Request& req,
                                                                            const Next& next) -> Response {
        const auto res = detail::resolve_from_request(req, opts, lower_header);
        switch (res.status) {
            case detail::ResolveStatus::already_set:
                return next();
            case detail::ResolveStatus::invalid:
                return detail::default_bad_request(req, res.error);
            case detail::ResolveStatus::none:
                return opts.on_unauthenticated ? opts.on_unauthenticated(req) : detail::default_unauthenticated(req);
            case detail::ResolveStatus::resolved: {
                const ScopedUser scope(res.view(), detail::AlreadyValidated{});
                return next();
            }
        }
        return detail::default_unauthenticated(req);
    };
}

// Like require(), and additionally requires the authenticated user to match
// the resolved owner_spec. Empty/unset owner_spec fails closed with 403.
[[nodiscard]] inline auto require_owner(std::string_view owner_spec, Options opts = {}) -> Middleware {
    std::string resolved_owner = resolve_owner(owner_spec);
    std::string lower_header = detail::ascii_lower(opts.header);
    if (!opts.resolver) {
        return [resolved_owner = std::move(resolved_owner), lower_header = std::move(lower_header),
                trust_loopback = opts.trust_loopback, trust_configured_proxies = opts.trust_configured_proxies,
                allow_empty_peer = opts.allow_empty_peer_for_tests, accept_api_key = opts.accept_api_key_owner,
                on_unauth = std::move(opts.on_unauthenticated)](const Request& req, const Next& next) -> Response {
            if (resolved_owner.empty()) {
                return detail::default_forbidden(req);
            }
            const auto res = detail::resolve_view_only(req, lower_header, trust_loopback, trust_configured_proxies,
                                                       allow_empty_peer, accept_api_key);
            switch (res.status) {
                case detail::ResolveStatus::already_set:
                    if (Context::current().user != resolved_owner) {
                        return detail::default_forbidden(req);
                    }
                    return next();
                case detail::ResolveStatus::invalid:
                    return detail::default_bad_request(req, res.error);
                case detail::ResolveStatus::none:
                    return on_unauth ? on_unauth(req) : detail::default_unauthenticated(req);
                case detail::ResolveStatus::resolved: {
                    if (res.user_view != resolved_owner) {
                        return detail::default_forbidden(req);
                    }
                    const ScopedUser scope(res.user_view, detail::AlreadyValidated{});
                    return next();
                }
            }
            return detail::default_forbidden(req);
        };
    }
    return [resolved_owner = std::move(resolved_owner), opts = std::move(opts),
            lower_header = std::move(lower_header)](const Request& req, const Next& next) -> Response {
        if (resolved_owner.empty()) {
            return detail::default_forbidden(req);
        }
        const auto res = detail::resolve_from_request(req, opts, lower_header);
        switch (res.status) {
            case detail::ResolveStatus::already_set:
                if (Context::current().user != resolved_owner) {
                    return detail::default_forbidden(req);
                }
                return next();
            case detail::ResolveStatus::invalid:
                return detail::default_bad_request(req, res.error);
            case detail::ResolveStatus::none:
                return opts.on_unauthenticated ? opts.on_unauthenticated(req) : detail::default_unauthenticated(req);
            case detail::ResolveStatus::resolved: {
                const auto uid = res.view();
                if (uid != resolved_owner) {
                    return detail::default_forbidden(req);
                }
                const ScopedUser scope(uid, detail::AlreadyValidated{});
                return next();
            }
        }
        return detail::default_forbidden(req);
    };
}

// Returns base when user matches a non-empty resolved owner, else base/"users"/user.
[[nodiscard]] inline auto data_dir(std::string_view user, const std::filesystem::path& base = web::data_dir(),
                                   std::string_view owner = {}) -> std::filesystem::path {
    if (!is_valid_id(user)) {
        throw std::invalid_argument("web::user: invalid user id");
    }
    const std::string_view resolved_owner = detail::resolve_owner_view(owner);
    if (!resolved_owner.empty() && user == resolved_owner) {
        return base;
    }
    const auto& base_str = base.native();
    std::string out;
    out.reserve(base_str.size() + 8 + user.size());
    out.append(base_str);
    if (!out.empty() && out.back() != '/') {
        out.push_back('/');
    }
    out.append("users/");
    out.append(user);
    return {std::move(out)};
}

namespace detail {

inline void ensure_private_dir(const std::filesystem::path& dir) {
    namespace fs = std::filesystem;
    std::error_code ec;
    if (const auto parent = dir.parent_path(); !parent.empty()) {
        fs::create_directories(parent, ec);
        if (ec) {
            throw fs::filesystem_error("web::user: cannot create parent directory", parent, ec);
        }
    }
    if (::mkdir(dir.c_str(), S_IRWXU) == 0) {
        return;
    }
    if (errno != EEXIST) {
        throw fs::filesystem_error("web::user: cannot create directory", dir,
                                   std::error_code(errno, std::generic_category()));
    }
    const auto st = fs::symlink_status(dir, ec);
    if (ec || st.type() != fs::file_type::directory) {
        throw std::runtime_error("web::user: path exists and is not a real directory: " + dir.string());
    }
    fs::permissions(dir, fs::perms::owner_all, fs::perm_options::replace | fs::perm_options::nofollow, ec);
    if (ec) {
        throw fs::filesystem_error("web::user: cannot set directory permissions", dir, ec);
    }
}

} // namespace detail

// Creates the user's data directory if missing. For non-owner directories, creates
// users/ and the user dir atomically with 0700 permissions (no world-readable window).
[[nodiscard]] inline auto ensure_data_dir(std::string_view user, const std::filesystem::path& base = web::data_dir(),
                                          std::string_view owner = {}) -> std::filesystem::path {
    const std::filesystem::path dir = data_dir(user, base, owner);
    if (dir == base) {
        std::filesystem::create_directories(dir);
        return dir;
    }
    detail::ensure_private_dir(base / "users");
    detail::ensure_private_dir(dir);
    return dir;
}

[[nodiscard]] inline auto current_data_dir(const std::filesystem::path& base = web::data_dir(),
                                           std::string_view owner = {}) -> std::filesystem::path {
    return data_dir(current(), base, owner);
}

[[nodiscard]] inline auto ensure_current_data_dir(const std::filesystem::path& base = web::data_dir(),
                                                  std::string_view owner = {}) -> std::filesystem::path {
    return ensure_data_dir(current(), base, owner);
}

// ── Dev user switcher & snap-in account menu ──────────────────────────────────

struct DevSwitchOptions {
    std::string env_var = "REVET_DEV_USER_SWITCH";
    std::string cookie_name = "revet_dev_user";
    std::string endpoint = "/_revet/dev-user";
    bool trust_loopback = true;
    bool trust_configured_proxies = true;
    bool allow_empty_peer_for_tests = false;
};

[[nodiscard]] inline auto dev_switch_enabled(std::string_view env_var = "REVET_DEV_USER_SWITCH") noexcept -> bool {
    if (env_var.empty() || env_var.size() >= 128) {
        return false;
    }
    std::array<char, 128> buf{};
    std::memcpy(buf.data(), env_var.data(), env_var.size());
    const char* val = std::getenv(buf.data());
    return val != nullptr && std::string_view(val) == "1";
}

namespace detail {

[[nodiscard]] inline auto safe_local_redirect(std::string_view rd) -> std::string_view {
    if (rd.empty() || rd.front() != '/' || rd.starts_with("//") || rd.starts_with("/\\")) {
        return "/";
    }
    for (const char c : rd) {
        const auto u = static_cast<unsigned char>(c);
        if (c == '\\' || u < 0x20U || u == 0x7FU) {
            return "/";
        }
    }
    return rd;
}

[[nodiscard]] inline auto is_same_origin_post(const Request& req) noexcept -> bool {
    const auto sfs = req.headers.get_view("sec-fetch-site");
    if (sfs.empty()) {
        return true;
    }
    return web::detail::ascii_iequals(sfs, "same-origin") || web::detail::ascii_iequals(sfs, "none");
}

struct DevSwitchState {
    std::atomic<bool> active{false};
    DevSwitchOptions opts;
};

inline auto dev_switch_state() -> DevSwitchState& {
    static DevSwitchState s;
    return s;
}

[[nodiscard]] inline auto dev_cookie_user(const Request& req) -> std::optional<std::string_view> {
    const auto& st = dev_switch_state();
    if (!st.active.load(std::memory_order_acquire)) {
        return std::nullopt;
    }
    const auto& o = st.opts;
    if (!dev_switch_enabled(o.env_var)) {
        return std::nullopt;
    }
    const bool trusted = req.peer_ip.empty()
                             ? o.allow_empty_peer_for_tests
                             : ((o.trust_loopback && is_loopback_ip(req.peer_ip)) ||
                                (o.trust_configured_proxies && rate_limit::trusted_proxies().contains(req.peer_ip)));
    if (!trusted) {
        return std::nullopt;
    }
    if (const auto raw = req.cookies.get_view(o.cookie_name); !raw.empty()) {
        const auto trimmed = trim_ascii_ws(raw);
        if (is_valid_id(trimmed)) {
            return trimmed;
        }
    }
    return std::nullopt;
}

inline auto handle_dev_switch_post(const Request& req, const DevSwitchOptions& opts) -> Response {
    if (!dev_switch_enabled(opts.env_var)) {
        return detail::default_forbidden(req);
    }
    const bool trusted = req.peer_ip.empty()
                             ? opts.allow_empty_peer_for_tests
                             : ((opts.trust_loopback && is_loopback_ip(req.peer_ip)) ||
                                (opts.trust_configured_proxies && rate_limit::trusted_proxies().contains(req.peer_ip)));
    if (!trusted || !is_same_origin_post(req)) {
        return detail::default_forbidden(req);
    }
    const std::string_view target = trim_ascii_ws(req.form.get_view("user"));
    if (!target.empty() && !is_valid_id(target)) {
        return default_bad_request(req, "invalid user id");
    }
    Response resp = redirect_safe(req.form.get_view("rd", "/"));
    resp.cookies[opts.cookie_name] = std::string(target);
    return resp;
}

inline constexpr std::string_view k_account_menu_css =
    ".rv-acct{position:relative;display:inline-block}"
    ".rv-acct>summary{list-style:none;cursor:pointer;display:inline-flex;align-items:center;gap:.4em;"
    "padding:.35rem .65rem;border:1px solid color-mix(in srgb,currentColor 22%,transparent);border-radius:6px;"
    "font-size:.875rem;line-height:1.2;user-select:none}"
    ".rv-acct>summary::-webkit-details-marker{display:none}"
    ".rv-acct-badge{font-size:.7rem;text-transform:uppercase;letter-spacing:.04em;opacity:.7}"
    ".rv-acct-pop{position:absolute;right:0;top:calc(100% + 6px);min-width:11rem;z-index:1000;"
    "padding:.35rem;border-radius:8px;border:1px solid color-mix(in srgb,currentColor 20%,transparent);"
    "background:Canvas;color:CanvasText;box-shadow:0 8px 24px "
    "rgba(0,0,0,.28);display:flex;flex-direction:column;gap:2px}"
    ".rv-acct-sec{font-size:.7rem;text-transform:uppercase;letter-spacing:.05em;opacity:.6;padding:.25rem .5rem .15rem}"
    ".rv-acct-list{max-height:14rem;overflow:auto;display:flex;flex-direction:column;gap:2px}"
    ".rv-acct-item{display:block;width:100%;text-align:left;background:none;border:0;color:inherit;"
    "font:inherit;font-size:.85rem;padding:.35rem .55rem;border-radius:5px;cursor:pointer;text-decoration:none}"
    ".rv-acct-item:hover,.rv-acct-item:focus-visible{background:color-mix(in srgb,currentColor 12%,transparent)}"
    ".rv-acct-item[aria-current='true']{font-weight:600;background:color-mix(in srgb,currentColor 16%,transparent)}"
    ".rv-acct-sep{border:0;border-top:1px solid color-mix(in srgb,currentColor 15%,transparent);margin:.25rem 0}";

} // namespace detail

// One-line setup in site_init(): registers the POST endpoint route (runs behind
// global CSRF middleware) and enables dev-cookie resolution inside identify/require/
// require_owner ONLY when opts.env_var == "1" (zero route/overhead in prod).
inline void install_dev_switcher(DevSwitchOptions opts = {}) {
    if (!dev_switch_enabled(opts.env_var)) {
        return;
    }
    auto& st = detail::dev_switch_state();
    st.opts = opts;
    st.active.store(true, std::memory_order_release);
    add_route(Route{.path = opts.endpoint, .post = [opts = std::move(opts)](const Request& req) -> Response {
                        return detail::handle_dev_switch_post(req, opts);
                    }});
}

struct AccountMenuOptions {
    std::string switch_url;
    std::string logout_url;
    std::string dev_endpoint = "/_revet/dev-user";
    std::string dev_env_var = "REVET_DEV_USER_SWITCH";
    std::string dev_cookie_name = "revet_dev_user";
    std::string return_to = "/";
    bool trust_loopback = true;
    bool trust_configured_proxies = true;
    bool allow_empty_peer_for_tests = false;
    std::vector<std::string> dev_users;
};

// Zero-JS snap-in account menu showing the active user, Switch account, Sign out,
// and (only when dev_switch_enabled() is true on a trusted peer) one-click dev user switching.
[[nodiscard]] inline auto account_menu(const Request& req, const AccountMenuOptions& opts = {}) -> html::Node {
    const auto active = current_opt();
    if (!active) {
        return {};
    }
    html::detail::ui_css_registry().emplace("revet_account_menu", detail::k_account_menu_css);

    const bool peer_trusted =
        req.peer_ip.empty() ? opts.allow_empty_peer_for_tests
                            : ((opts.trust_loopback && is_loopback_ip(req.peer_ip)) ||
                               (opts.trust_configured_proxies && rate_limit::trusted_proxies().contains(req.peer_ip)));
    const bool dev_on = peer_trusted && dev_switch_enabled(opts.dev_env_var) && !opts.dev_users.empty();
    const bool dev_impersonating = dev_on && !req.cookies.get_view(opts.dev_cookie_name).empty();

    html::Node pop;
    if (dev_on) {
        pop += html::div{html::attr.class_("rv-acct-sec"), "Switch user (dev)"};
        html::Node list;
        for (const auto& u : opts.dev_users) {
            if (!is_valid_id(u)) {
                continue;
            }
            const bool is_cur = (u == *active);
            list += html::form{
                html::attr("method", "post"),
                html::attr("action", opts.dev_endpoint),
                web::csrf::field(req),
                html::input{html::attr.type("hidden"), html::attr.name("user"), html::attr.value(u)},
                html::input{html::attr.type("hidden"), html::attr.name("rd"), html::attr.value(opts.return_to)},
                html::button{html::attr.class_("rv-acct-item"), html::attr.type("submit"),
                             is_cur ? html::attr("aria-current", "true") : html::Node{}, u}};
        }
        pop += html::div{html::attr.class_("rv-acct-list"), std::move(list)};
        if (dev_impersonating) {
            pop += html::form{
                html::attr("method", "post"),
                html::attr("action", opts.dev_endpoint),
                web::csrf::field(req),
                html::input{html::attr.type("hidden"), html::attr.name("user"), html::attr.value("")},
                html::input{html::attr.type("hidden"), html::attr.name("rd"), html::attr.value(opts.return_to)},
                html::button{html::attr.class_("rv-acct-item"), html::attr.type("submit"), "Reset to signed-in user"}};
        }
        if (!opts.switch_url.empty() || !opts.logout_url.empty()) {
            pop += html::hr{html::attr.class_("rv-acct-sep")};
        }
    }
    if (!opts.switch_url.empty()) {
        pop += html::a{html::attr.class_("rv-acct-item"), html::attr.href(opts.switch_url), "Switch account"};
    }
    if (!opts.logout_url.empty()) {
        pop += html::form{html::attr("method", "post"), html::attr("action", opts.logout_url), web::csrf::field(req),
                          html::button{html::attr.class_("rv-acct-item"), html::attr.type("submit"), "Sign out"}};
    }

    return html::details{html::attr.class_("rv-acct"),
                         html::summary{html::span{std::string(*active)},
                                       dev_impersonating
                                           ? html::Node{html::span{html::attr.class_("rv-acct-badge"), "dev"}}
                                           : html::Node{}},
                         html::div{html::attr.class_("rv-acct-pop"), std::move(pop)}};
}

} // namespace web::user
