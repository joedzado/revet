#pragma once

// API keys: long-lived keys for scripts, agents, Shortcuts and devices that call your /api routes.
//
// A person creates a key on a page in your app (behind your sign-in), copies it once, and pastes it
// into the client. The server keeps only a hash. Each key has a name, scopes, an optional expiry, and
// a last-used time; revoking it takes effect on the next request.
//
//   // 1. Schema, once (site_init):
//   auto h = resources::db<db::Write>();
//   web::auth::api_keys::create_schema(h);
//
//   // 2. Protect a route (any file under app/routes/api/):
//   auto api_guards() -> std::vector<web::Middleware> {
//       return {web::auth::api_keys::require([] { return resources::db<db::Write>(); }, "mail:read")};
//   }
//   // In the handler: web::auth::api_keys::principal().name (and .owner for a user's key)
//
//   // 3. A page to create and revoke keys (keep it behind your sign-in):
//   //    app/routes/settings/api-keys.cpp, see manage() and handle() below.
//
// Keys look like `rvk_3f9a1c0d2b7e_<43 random chars><8 hex>`. The middle part is a public id (shown in
// the list and in logs), then the secret, then a CRC32 of everything before it, so a typo or a string
// that only looks like a key is refused without a database lookup, and secret scanners can tell a real
// key from noise. Send them as `Authorization: Bearer <key>`.
//
// Keys belong to the app (owner "") or to one user (owner = a user id, e.g. from web::auth). A
// multi-user app sets Page::owner per request and checks principal().owner in its handlers.
//
// Bad keys are counted per client address (REVET_TRUSTED_PROXIES decides what the address is behind a
// proxy). Past Options::max_failures within a minute, that client gets 429 for anything the cache
// cannot accept, so floods of guesses cost no database access while recently used keys keep working.
//
// Moving from a single shared token in an env var: pass {.legacy_env = "OLD_TOKEN"} to require().
// The old token keeps working (with every scope) until you remove the variable, and its use is
// logged with a warning (once a minute), so you can switch clients over one at a time.

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <charconv>
#include <format>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <sodium.h>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <vector>

#include "../crypto.hpp"
#include "../csrf.hpp"
#include "../html.hpp"
#include "../log.hpp"
#include "../rate_limit.hpp"
#include "../ui.hpp"
#include "../web.hpp"

namespace web::auth::api_keys {

// A key as stored (never with its secret).
struct Key {
    std::string id;    // public id, e.g. 3f9a1c0d2b7e
    std::string name;  // what the person called it ("Backup script on the NAS")
    std::string owner; // user id the key acts for; "" = the app itself
    std::vector<std::string> scopes;
    long long created_at = 0;
    long long expires_at = 0;   // 0 = never
    long long last_used_at = 0; // 0 = never used
    std::string last_used_ip;
    long long revoked_at = 0; // 0 = active

    [[nodiscard]] auto has_scope(std::string_view s) const -> bool {
        return std::ranges::any_of(scopes, [&](const std::string& x) -> bool { return x == s || x == "*"; });
    }
    [[nodiscard]] auto active(long long now) const -> bool {
        return revoked_at == 0 && (expires_at == 0 || expires_at > now);
    }
};

// What issue() returns. `key` is the only copy of the secret: show it once, never store or log it.
struct Issued {
    Key info;
    std::string key;
};

struct Options {
    // Accept the value of this environment variable as a key too (all scopes), for moving off a single
    // shared token. Empty variable = ignored. Remove the variable when every client has a real key.
    std::string legacy_env;
    // Also read the key from this query parameter (e.g. "key"). Only for clients that cannot send
    // headers; query strings end up in logs and browser history.
    std::string query_param;
    // Bad keys allowed per client address within a minute. Past it, anything the cache cannot accept
    // gets 429 until that minute is over. 0 = no limit.
    int max_failures = 10;
    // Seconds a checked key is trusted from memory. A revoke in this process applies at once; one made by
    // another process (a second instance, a CLI) applies within this time. 0 = read the database on
    // every request.
    long long cache_ttl = 10;
};

// What issue() creates.
struct NewKey {
    std::string name;
    std::vector<std::string> scopes; // single words such as "mail:read"; "*" means every scope
    long long expires_at = 0;        // unix seconds; 0 = never
    std::string owner;               // user id; "" = the app
};

namespace detail {

constexpr std::string_view k_prefix = "rvk_";
constexpr std::size_t k_id_bytes = 6;                         // 12 hex chars
constexpr std::size_t k_secret_bytes = 32;                    // 256 bits
constexpr std::size_t k_secret_len = 43;                      // base64url of k_secret_bytes, no padding
constexpr std::size_t k_body_len = 4 + 12 + 1 + k_secret_len; // rvk_<id>_<secret>
constexpr std::size_t k_check_len = 8;                        // CRC32 of the body, lowercase hex
constexpr long long k_touch_every = 60;                       // seconds between last-used writes per key

inline auto unix_now() -> long long {
    return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch())
        .count();
}

inline auto random_secret() -> std::string {
    web::crypto::init();
    std::array<unsigned char, k_secret_bytes> raw{};
    randombytes_buf(raw.data(), raw.size());
    std::string out(sodium_base64_ENCODED_LEN(raw.size(), sodium_base64_VARIANT_URLSAFE_NO_PADDING), '\0');
    sodium_bin2base64(out.data(), out.size(), raw.data(), raw.size(), sodium_base64_VARIANT_URLSAFE_NO_PADDING);
    out.resize(std::strlen(out.c_str()));
    return out;
}

// The secret is 256 random bits, so a fast hash is enough (no password stretching needed).
inline auto hash_secret(std::string_view secret) -> std::string {
    return web::crypto::sha256_hex(secret);
}

// CRC32 (IEEE, as zlib), for the key's checksum. Not a security measure: it only spots typos and noise.
inline auto crc32(std::string_view s) -> std::uint32_t {
    std::uint32_t c = 0xFFFFFFFFU;
    for (const char ch : s) {
        c ^= static_cast<std::uint8_t>(ch);
        for (int i = 0; i < 8; ++i) {
            c = (c >> 1U) ^ (0xEDB88320U & (0U - (c & 1U)));
        }
    }
    return ~c;
}

inline auto checksum(std::string_view body) -> std::string {
    return std::format("{:08x}", crc32(body));
}

inline auto is_hex(std::string_view s) -> bool {
    return std::ranges::all_of(s, [](char c) -> bool { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

inline auto is_b64url(std::string_view s) -> bool {
    return std::ranges::all_of(s, [](char c) -> bool {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '-' || c == '_';
    });
}

struct Parsed {
    std::string_view id;
    std::string_view secret;
};

// rvk_<id>_<secret><crc32>.
inline auto parse(std::string_view key) -> std::optional<Parsed> {
    if (key.size() != k_body_len + k_check_len || key.substr(k_body_len) != checksum(key.substr(0, k_body_len))) {
        return std::nullopt;
    }
    key = key.substr(0, k_body_len);
    if (!key.starts_with(k_prefix) || key.at(k_prefix.size() + (k_id_bytes * 2)) != '_') {
        return std::nullopt;
    }
    const auto id = key.substr(k_prefix.size(), k_id_bytes * 2);
    const auto secret = key.substr(k_body_len - k_secret_len);
    if (!is_hex(id) || !is_b64url(secret)) {
        return std::nullopt;
    }
    return Parsed{.id = id, .secret = secret};
}

inline auto split_scopes(std::string_view s) -> std::vector<std::string> {
    std::vector<std::string> out;
    while (!s.empty()) {
        const auto sp = s.find(' ');
        if (const auto part = s.substr(0, sp); !part.empty()) {
            out.emplace_back(part);
        }
        s = sp == std::string_view::npos ? std::string_view{} : s.substr(sp + 1);
    }
    return out;
}

inline auto join_scopes(const std::vector<std::string>& v) -> std::string {
    std::string out;
    for (const auto& s : v) {
        if (s.empty() || s.contains(' ')) {
            continue;
        }
        if (!out.empty()) {
            out += ' ';
        }
        out += s;
    }
    return out;
}

constexpr std::string_view k_select_all =
    "SELECT id, name, owner, scopes, created_at, COALESCE(expires_at, 0), COALESCE(last_used_at, 0), "
    "COALESCE(last_used_ip, ''), COALESCE(revoked_at, 0) FROM revet_api_keys ORDER BY created_at DESC, id";
constexpr std::string_view k_select_owner =
    "SELECT id, name, owner, scopes, created_at, COALESCE(expires_at, 0), COALESCE(last_used_at, 0), "
    "COALESCE(last_used_ip, ''), COALESCE(revoked_at, 0) FROM revet_api_keys WHERE owner = ? "
    "ORDER BY created_at DESC, id";
constexpr std::string_view k_select_one =
    "SELECT id, name, owner, scopes, created_at, COALESCE(expires_at, 0), COALESCE(last_used_at, 0), "
    "COALESCE(last_used_ip, ''), COALESCE(revoked_at, 0), secret_hash FROM revet_api_keys WHERE id = ?";

template<typename Row>
auto key_from(const Row& r) -> Key {
    return Key{.id = std::get<0>(r),
               .name = std::get<1>(r),
               .owner = std::get<2>(r),
               .scopes = split_scopes(std::get<3>(r)),
               .created_at = std::get<4>(r),
               .expires_at = std::get<5>(r),
               .last_used_at = std::get<6>(r),
               .last_used_ip = std::get<7>(r),
               .revoked_at = std::get<8>(r)};
}

// Keys seen recently, so a request with a known key reads no database. Entries live Options::cache_ttl
// seconds; revoke() drops its entry at once. Unknown ids are not cached.
struct Cached {
    Key key;
    std::string secret_hash;
    long long loaded_at = 0;
};

struct SvHash {
    using is_transparent = void;
    auto operator()(std::string_view sv) const noexcept -> std::size_t {
        return std::hash<std::string_view>{}(sv);
    }
};

struct Cache {
    static constexpr std::size_t k_max_entries = 4096;
    std::mutex m;
    std::unordered_map<std::string, Cached, SvHash, std::equal_to<>> by_id;
    std::uint64_t rev_gen = 0;
};

inline auto cache() -> Cache& {
    static Cache c;
    return c;
}

inline void forget(std::string_view id) {
    auto& c = cache();
    const std::scoped_lock lock(c.m);
    ++c.rev_gen;
    if (const auto it = c.by_id.find(id); it != c.by_id.end()) {
        c.by_id.erase(it);
    }
}

// accept_touch: valid, but its last-use time is due a write.
enum class Fast : std::uint8_t { accept, accept_touch, refuse, need_db };

inline auto fast_check(std::string_view id, std::string_view hash, long long now, long long ttl, Key& out) -> Fast {
    if (ttl <= 0) {
        return Fast::need_db;
    }
    auto& c = cache();
    const std::scoped_lock lock(c.m);
    const auto it = c.by_id.find(id);
    if (it == c.by_id.end() || now - it->second.loaded_at >= ttl) {
        return Fast::need_db;
    }
    const auto& e = it->second;
    if (!web::crypto::secure_eq(hash, e.secret_hash) || !e.key.active(now)) {
        return Fast::refuse;
    }
    out = e.key;
    return now - e.key.last_used_at >= k_touch_every ? Fast::accept_touch : Fast::accept;
}

template<typename H>
auto verify_hashed(H& h, std::string_view id, std::string_view hash, std::string_view ip, long long now,
                   long long ttl = 10) -> std::optional<Key> {
    std::uint64_t gen_before = 0;
    {
        auto& c = cache();
        const std::scoped_lock lock(c.m);
        gen_before = c.rev_gen;
    }
    const auto rows =
        h.template query_as<std::string, std::string, std::string, std::string, long long, long long, long long,
                            std::string, long long, std::string>(k_select_one, std::string(id));
    if (rows.empty()) {
        return std::nullopt;
    }
    const auto& row = rows.front();
    Key k = key_from(row);
    const bool match = web::crypto::secure_eq(hash, std::get<9>(row));
    if (match && k.active(now) && now - k.last_used_at >= k_touch_every) {
        h.exec("UPDATE revet_api_keys SET last_used_at = ?, last_used_ip = ? WHERE id = ?", now, std::string(ip), k.id);
        k.last_used_at = now;
        k.last_used_ip = std::string(ip);
    }
    if (ttl > 0 && match && k.active(now)) {
        auto& c = cache();
        const std::scoped_lock lock(c.m);
        if (c.rev_gen == gen_before) {
            if (c.by_id.size() >= Cache::k_max_entries && !c.by_id.contains(k.id)) {
                std::erase_if(c.by_id, [&](const auto& kv) -> bool { return now - kv.second.loaded_at >= ttl; });
                if (c.by_id.size() >= Cache::k_max_entries) {
                    auto oldest = c.by_id.begin();
                    for (auto it = c.by_id.begin(); it != c.by_id.end(); ++it) {
                        if (it->second.loaded_at < oldest->second.loaded_at) {
                            oldest = it;
                        }
                    }
                    if (oldest != c.by_id.end()) {
                        c.by_id.erase(oldest);
                    }
                }
            }
            c.by_id.insert_or_assign(k.id, Cached{.key = k, .secret_hash = std::get<9>(row), .loaded_at = now});
        }
    }
    if (!match || !k.active(now)) {
        return std::nullopt;
    }
    return k;
}

// Bad keys per client address, counted over 60 s from the first one.
struct Strikes {
    static constexpr std::size_t k_max_clients = 10'000;
    static constexpr long long k_window = 60;
    struct Entry {
        long long since = 0;
        int count = 0;
    };
    std::mutex m;
    std::unordered_map<std::string, Entry> by_client;
};

inline auto strikes() -> Strikes& {
    static Strikes s;
    return s;
}

// Seconds until this client may be looked up again; 0 = not limited.
inline auto limited_for(const std::string& client, long long now, int max) -> long long {
    if (max <= 0) {
        return 0;
    }
    auto& s = strikes();
    const std::scoped_lock lock(s.m);
    const auto it = s.by_client.find(client);
    if (it == s.by_client.end() || it->second.count < max) {
        return 0;
    }
    return std::max(0LL, it->second.since + Strikes::k_window - now);
}

// Count a bad key. True when this one reached the limit (log it once).
inline auto strike(const std::string& client, long long now, int max) -> bool {
    if (max <= 0) {
        return false;
    }
    auto& s = strikes();
    const std::scoped_lock lock(s.m);
    const auto expired = [&](const Strikes::Entry& e) -> bool { return now - e.since >= Strikes::k_window; };
    if (s.by_client.size() >= Strikes::k_max_clients && !s.by_client.contains(client)) {
        std::erase_if(s.by_client, [&](const auto& kv) -> bool { return expired(kv.second); });
        if (s.by_client.size() >= Strikes::k_max_clients) {
            // Preserve active blocks; drop only sub-threshold entries under spoofed-IP floods.
            std::erase_if(s.by_client, [&](const auto& kv) -> bool { return kv.second.count < max; });
        }
        if (s.by_client.size() >= Strikes::k_max_clients) {
            // Every slot is an active lockout: evict the oldest lockout so new attackers are still tracked.
            const auto oldest = std::ranges::min_element(
                s.by_client, [](const auto& a, const auto& b) -> bool { return a.second.since < b.second.since; });
            if (oldest != s.by_client.end()) {
                s.by_client.erase(oldest);
            }
        }
    }
    auto& e = s.by_client[client];
    if (e.count == 0 || expired(e)) {
        e = Strikes::Entry{.since = now};
    }
    return ++e.count == max;
}

// True at most once a minute per variable, so a client polling with the old token does not flood the log.
inline auto legacy_warn_due(const std::string& env, long long now) -> bool {
    static std::mutex m;
    static std::map<std::string, long long, std::less<>> last;
    const std::scoped_lock lock(m);
    auto& t = last[env];
    if (now - t < 60) {
        return false;
    }
    t = now;
    return true;
}

struct Outcome {
    std::optional<Key> key;
    long long retry_after = 0; // > 0: this client is over Options::max_failures
};

template<typename Open>
auto check(Open& open, const Request& req, const Options& opts) -> Outcome {
    std::string_view presented;
    if (const auto auth = req.headers.get_view("authorization");
        auth.size() > 7 && web::detail::ascii_iequals(auth.substr(0, 7), "bearer ")) {
        presented = auth.substr(7);
    } else if (!opts.query_param.empty()) {
        presented = req.query.get_view(opts.query_param);
    }
    if (presented.empty()) {
        return {};
    }
    const auto now = unix_now();
    if (!opts.legacy_env.empty()) {
        const char* legacy = std::getenv(opts.legacy_env.c_str());
        if (legacy != nullptr && *legacy != '\0' && web::crypto::secure_eq(presented, legacy)) {
            if (legacy_warn_due(opts.legacy_env, now)) {
                log::warn("api_keys: request to {} used the legacy {} token; give that client its own key "
                          "(logged once a minute)",
                          static_cast<std::string>(req.path), opts.legacy_env);
            }
            return {.key = Key{.id = "legacy", .name = "legacy " + opts.legacy_env, .scopes = {"*"}}};
        }
    }
    std::optional<std::string> client_cache;
    const auto get_client = [&] -> const std::string& {
        if (!client_cache) {
            client_cache = web::rate_limit::client_ip(req);
        }
        return *client_cache;
    };
    const auto refuse = [&] -> Outcome {
        const auto& client = get_client();
        const long long wait = limited_for(client, now, opts.max_failures);
        if (wait > 0) {
            return {.retry_after = wait};
        }
        if (strike(client, now, opts.max_failures)) {
            log::warn("api_keys: {} bad keys from {} within a minute; refusing its uncached keys for a minute",
                      opts.max_failures, client);
        }
        return {};
    };

    const auto parsed = parse(presented);
    if (!parsed) {
        return refuse();
    }
    const auto hash = hash_secret(parsed->secret);
    Key key;
    switch (fast_check(parsed->id, hash, now, opts.cache_ttl, key)) {
        case Fast::accept:
            return {.key = std::move(key)};
        case Fast::accept_touch:
            if (limited_for(get_client(), now, opts.max_failures) > 0) {
                return {.key = std::move(key)}; // valid; the last-use write can wait
            }
            break;
        case Fast::refuse:
            return refuse();
        case Fast::need_db:
            if (limited_for(get_client(), now, opts.max_failures) > 0) {
                return refuse();
            }
            break;
    }
    auto h = open(); // only on a cache miss or a due last-use write; released before the handler runs
    auto found = verify_hashed(h, parsed->id, hash, get_client(), now, opts.cache_ttl);
    if (!found) {
        return refuse();
    }
    return {.key = std::move(found)};
}

} // namespace detail

template<typename H>
void create_schema(H& h) {
    h.exec("CREATE TABLE IF NOT EXISTS revet_api_keys ("
           " id TEXT PRIMARY KEY,"
           " name TEXT NOT NULL,"
           " owner TEXT NOT NULL DEFAULT '',"
           " secret_hash TEXT NOT NULL,"
           " scopes TEXT NOT NULL,"
           " created_at BIGINT NOT NULL,"
           " expires_at BIGINT,"
           " last_used_at BIGINT,"
           " last_used_ip TEXT,"
           " revoked_at BIGINT)");
    h.exec("CREATE INDEX IF NOT EXISTS revet_api_keys_owner ON revet_api_keys (owner)");
}

// Create a key. The returned Issued::key is the only copy of the secret.
template<typename H>
auto issue(H& h, const NewKey& k, long long now = detail::unix_now()) -> Issued {
    const auto id = web::crypto::random_hex(detail::k_id_bytes);
    const auto secret = detail::random_secret();
    const auto joined = detail::join_scopes(k.scopes);
    const std::string name = k.name.empty() ? "unnamed key" : k.name;
    h.exec("INSERT INTO revet_api_keys (id, name, owner, secret_hash, scopes, created_at, expires_at) "
           "VALUES (?, ?, ?, ?, ?, ?, ?)",
           id, name, k.owner, detail::hash_secret(secret), joined, now,
           k.expires_at > 0 ? std::optional<long long>(k.expires_at) : std::nullopt);
    const auto body = std::string(detail::k_prefix) + id + "_" + secret;
    return Issued{.info = Key{.id = id,
                              .name = name,
                              .owner = k.owner,
                              .scopes = detail::split_scopes(joined),
                              .created_at = now,
                              .expires_at = k.expires_at},
                  .key = body + detail::checksum(body)};
}

// Keys, newest first, revoked ones included: every key, or only those of one owner ("" = the app's).
template<typename H>
auto list(H& h, std::optional<std::string_view> owner = std::nullopt) -> std::vector<Key> {
    using Row = std::tuple<std::string, std::string, std::string, std::string, long long, long long, long long,
                           std::string, long long>;
    const auto rows = [&] -> std::vector<Row> {
        if (owner) {
            return h.template query_as<std::string, std::string, std::string, std::string, long long, long long,
                                       long long, std::string, long long>(detail::k_select_owner, std::string(*owner));
        }
        return h.template query_as<std::string, std::string, std::string, std::string, long long, long long, long long,
                                   std::string, long long>(detail::k_select_all);
    }();
    std::vector<Key> out;
    out.reserve(rows.size());
    for (const auto& r : rows) {
        out.push_back(detail::key_from(r));
    }
    return out;
}

// Returns false when there was no such active key (of that owner, when one is given).
template<typename H>
auto revoke(H& h, std::string_view id, std::optional<std::string_view> owner = std::nullopt,
            long long now = detail::unix_now()) -> bool {
    const auto updated = owner
                             ? h.template scalar<std::string>(
                                   "UPDATE revet_api_keys SET revoked_at = ? WHERE id = ? AND owner = ? AND revoked_at "
                                   "IS NULL RETURNING id",
                                   now, std::string(id), std::string(*owner))
                             : h.template scalar<std::string>(
                                   "UPDATE revet_api_keys SET revoked_at = ? WHERE id = ? AND revoked_at IS NULL "
                                   "RETURNING id",
                                   now, std::string(id));
    if (!updated) {
        return false;
    }
    detail::forget(id);
    return true;
}

// Check a presented key against the database (no cache, no failure counting). Records last use, at
// most once a minute per key. nullopt = refuse.
template<typename H>
auto verify(H& h, std::string_view presented, std::string_view ip = {}, long long now = detail::unix_now())
    -> std::optional<Key> {
    const auto parsed = detail::parse(presented);
    if (!parsed) {
        return std::nullopt;
    }
    return detail::verify_hashed(h, parsed->id, detail::hash_secret(parsed->secret), ip, now);
}

// Whether a string is shaped like a key and its checksum matches. No database; says nothing about
// whether the key exists. For secret scanners and client-side validation.
inline auto well_formed(std::string_view key) -> bool {
    return key.size() == detail::k_body_len + detail::k_check_len && detail::parse(key).has_value();
}

// The key that authenticated this request. Only inside routes guarded by require().
inline auto principal() -> const Key& {
    return web::api::principal<Key>();
}

// The key on this request (Authorization: Bearer, or opts.query_param), if it is valid. Does not check
// scopes: use Key::has_scope(). For code that checks auth inline instead of through require(). A client
// over opts.max_failures gets nullopt here; require() answers it with 429.
template<typename Open>
auto authenticate(Open& open, const Request& req, const Options& opts = {}) -> std::optional<Key> {
    return detail::check(open, req, opts).key;
}

// Guard for api_guards(): a valid key that has every listed scope. 401 without a valid key, 403 when
// the key lacks a scope, 429 when the client sent too many bad keys. `open` returns a writable handle
// (last use is recorded), e.g. [] { return resources::db<db::Write>(); }.
template<typename Open>
auto require(Open open, std::vector<std::string> scopes, Options opts = {}) -> Middleware {
    return [open = std::move(open), scopes = std::move(scopes),
            opts = std::move(opts)](const Request& req, const Next& next) mutable -> Response {
        auto out = detail::check(open, req, opts);
        if (out.retry_after > 0) {
            return web::rate_limit::too_many(req, std::chrono::seconds(out.retry_after));
        }
        if (!out.key) {
            return api::error(status::unauthorized, "missing or invalid API key");
        }
        for (const auto& s : scopes) {
            if (!out.key->has_scope(s)) {
                return api::error(status::forbidden, "API key lacks scope " + s);
            }
        }
        Context::current().states[typeid(web::detail::PrincipalKey<Key>)] = std::move(*out.key);
        return next();
    };
}

template<typename Open>
auto require(Open open, std::string scope, Options opts = {}) -> Middleware {
    return require(std::move(open), std::vector<std::string>{std::move(scope)}, std::move(opts));
}

// ── Key management page ──────────────────────────────────────────────────────
//
// Two calls make the whole page. Mount it only behind your sign-in: whoever can open it can create keys.
//
//   // app/routes/settings/api-keys.cpp
//   namespace ak = web::auth::api_keys;
//   const ak::Page page{.action = "/settings/api-keys",
//                       .scopes = {{"mail:read", "Search and read mail"}}};
//   auto render_get(const web::Request& req) {
//       auto h = resources::db<db::Write>();
//       return ak::no_store(layout_main(req, "API keys", ak::manage(req, h, page)));
//   }
//   auto render_post(const web::Request& req) {
//       auto h = resources::db<db::Write>();
//       const auto done = ak::handle(req, h, page);
//       return ak::no_store(layout_main(req, "API keys", ak::manage(req, h, page, done)));
//   }
//
// The markup uses plain class names (ak-*) so the app's CSS can style it; it reads fine unstyled.

struct Scope {
    std::string name;  // "mail:read"
    std::string label; // "Search and read mail"
};

struct Page {
    std::string action;        // this page's URL; forms post here
    std::vector<Scope> scopes; // what a key can be given
    // Whose keys this page shows, creates and revokes: "" = the app's. In a multi-user app, copy the
    // page per request and set the signed-in user's id.
    std::string owner;
};

// What handle() did, for manage() to show.
struct Done {
    std::optional<Issued> issued; // a new key: shown once
    std::string message;
    bool error = false;
};

// Keeps the page (and the one-time key on it) out of caches.
inline auto no_store(Response resp) -> Response {
    resp.headers["Cache-Control"] = "no-store";
    return resp;
}

template<typename H>
auto handle(const Request& req, H& h, const Page& page) -> Done {
    const auto what = req.form.get("ak_action");
    if (what == "revoke") {
        const auto id = req.form.get("ak_id");
        return revoke(h, id, page.owner) ? Done{.message = "Key " + id + " revoked."}
                                         : Done{.message = "No active key " + id + ".", .error = true};
    }
    if (what != "create") {
        return Done{.message = "Unknown action.", .error = true};
    }
    const std::string name = req.form.get("ak_name");
    if (name.empty() || name.size() > 80) {
        return Done{.message = "Give the key a name of up to 80 characters, such as the device or script that uses it.",
                    .error = true};
    }
    std::vector<std::string> scopes;
    for (const auto& s : page.scopes) {
        if (req.form.get("ak_scope_" + s.name) == "on") {
            scopes.push_back(s.name);
        }
    }
    if (scopes.empty() && !page.scopes.empty()) {
        return Done{.message = "Pick at least one permission.", .error = true};
    }
    long long expires = 0;
    if (const auto raw_days = req.form.get_view("ak_days"); !raw_days.empty()) {
        int days = 0;
        const auto [ptr, ec] = std::from_chars(raw_days.data(), raw_days.data() + raw_days.size(), days);
        if (ec != std::errc{} || ptr != raw_days.data() + raw_days.size() || days < 0 || days > 3650) {
            return Done{.message = "Expiry days must be between 0 (never) and 3650.", .error = true};
        }
        if (days > 0) {
            expires = detail::unix_now() + (static_cast<long long>(days) * 86400);
        }
    }
    auto issued = issue(h, NewKey{.name = name, .scopes = scopes, .expires_at = expires, .owner = page.owner});
    log::info("api_keys: created key {} ({})", issued.info.id, issued.info.name); // never the secret
    return Done{.issued = std::move(issued), .message = "Key created."};
}

namespace detail {
inline auto when(long long t) -> std::string {
    if (t <= 0) {
        return "—";
    }
    const auto tt = static_cast<std::time_t>(t);
    std::tm tm{};
    localtime_r(&tt, &tm);
    std::array<char, 32> buf{};
    const auto n = std::strftime(buf.data(), buf.size(), "%Y-%m-%d %H:%M", &tm);
    return {buf.data(), n};
}

inline auto state_text(const Key& k, long long now) -> std::string {
    if (k.revoked_at != 0) {
        return "revoked " + when(k.revoked_at);
    }
    return k.active(now) ? "active" : "expired";
}
} // namespace detail

template<typename H>
auto manage(const Request& req, H& h, const Page& page, const Done& done = {}) -> html::Node {
    const auto now = detail::unix_now();
    std::vector<html::Node> notice;
    if (done.issued) {
        notice.emplace_back(html::div{
            html::attr.class_("ak-new"),
            html::p{html::b{"Copy this key now. "},
                    "It is shown only once; the server keeps only a hash. Paste it into the client that will use it."},
            html::input{html::attr.class_("ak-secret"), html::attr.type("text"), html::attr("readonly", ""),
                        html::attr.value(done.issued->key), ui::js::select_on_focus(), html::attr("size", "70"),
                        html::attr("autocomplete", "off"), html::attr("spellcheck", "false")},
            html::p{"Send it as ", html::code{"Authorization: Bearer <key>"}, "."}});
    } else if (!done.message.empty()) {
        notice.emplace_back(html::p{html::attr.class_(done.error ? "ak-error" : "ak-ok"), done.message});
    }

    std::vector<html::Node> scope_boxes;
    scope_boxes.reserve(page.scopes.size());
    for (const auto& s : page.scopes) {
        scope_boxes.emplace_back(
            html::label{html::attr.class_("ak-scope"),
                        html::input{html::attr.type("checkbox"), html::attr.name("ak_scope_" + s.name),
                                    page.scopes.size() == 1 ? html::attr("checked", "") : html::Node{}},
                        " ", s.label.empty() ? s.name : s.label, " ", html::code{s.name}});
    }
    const auto create = html::form{
        html::attr.class_("ak-create"),
        html::attr.post(),
        html::attr.action(page.action),
        web::csrf::field(req),
        html::input{html::attr.type("hidden"), html::attr.name("ak_action"), html::attr.value("create")},
        html::label{"Name ",
                    html::input{html::attr.type("text"), html::attr.name("ak_name"), html::attr("required", ""),
                                html::attr("maxlength", "80"), html::attr.placeholder("e.g. Backup script")}},
        html::join(scope_boxes),
        html::label{"Expires ", html::select{html::attr.name("ak_days"), html::option{html::attr.value("0"), "never"},
                                             html::option{html::attr.value("30"), "in 30 days"},
                                             html::option{html::attr.value("90"), "in 90 days"},
                                             html::option{html::attr.value("365"), "in a year"}}},
        html::button{html::attr.type("submit"), "Create key"}};

    const auto keys = list(h, page.owner);
    std::vector<html::Node> rows;
    rows.reserve(keys.size());
    for (const auto& k : keys) {
        const std::string state = detail::state_text(k, now);
        std::string scopes;
        for (const auto& s : k.scopes) {
            scopes += (scopes.empty() ? "" : " ") + s;
        }
        rows.emplace_back(html::tr{
            html::attr.class_(k.active(now) ? "ak-active" : "ak-inactive"), html::td{k.name},
            html::td{html::code{k.id}}, html::td{scopes}, html::td{detail::when(k.created_at)},
            html::td{k.last_used_at > 0
                         ? detail::when(k.last_used_at) + (k.last_used_ip.empty() ? "" : " from " + k.last_used_ip)
                         : std::string("never")},
            html::td{k.expires_at > 0 ? detail::when(k.expires_at) : std::string("never")}, html::td{state},
            html::td{
                k.active(now)
                    ? html::Node{html::form{
                          html::attr.post(), html::attr.action(page.action), web::csrf::field(req),
                          html::input{html::attr.type("hidden"), html::attr.name("ak_action"),
                                      html::attr.value("revoke")},
                          html::input{html::attr.type("hidden"), html::attr.name("ak_id"), html::attr.value(k.id)},
                          html::button{html::attr.type("submit"),
                                       ui::js::confirm("Revoke this key? Clients using it stop working."), "Revoke"}}}
                    : html::Node{}}});
    }
    return html::div{
        html::attr.class_("ak"),
        html::join(notice),
        html::h2{"New key"},
        create,
        html::h2{"Keys"},
        rows.empty()
            ? html::Node{html::p{"No keys yet."}}
            : html::Node{html::table{
                  html::attr.class_("ak-keys"),
                  html::thead{html::tr{html::th{"Name"}, html::th{"Id"}, html::th{"Scopes"}, html::th{"Created"},
                                       html::th{"Last used"}, html::th{"Expires"}, html::th{"State"}, html::th{""}}},
                  html::tbody{html::join(rows)}}}};
}

} // namespace web::auth::api_keys
