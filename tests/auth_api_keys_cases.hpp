// Test cases shared by the SQLite and Postgres API key tests. The including file defines W (its Write
// handle type) and KeyDb: a fixture with a `pool`, the revet_api_keys table created, `handle()`, `open()`
// returning a handle opener, and `static auto available() -> bool`.
#pragma once
#include <catch2/catch_test_macros.hpp>
#include <revet/auth/api_keys.hpp>
#include <string>
#include <utility>
#include <vector>

namespace api_keys_test {

namespace ak = web::auth::api_keys;

inline auto call(const web::Middleware& guard, const web::Request& req) -> web::Response {
    return guard(req, [] -> web::Response { return web::to_response("ok"); });
}

inline auto bearer(const std::string& key, std::string ip = "10.0.0.1") -> web::Request {
    web::Request req;
    req.method = web::Method::GET;
    req.path = web::Url("/api/thing");
    req.peer_ip = std::move(ip);
    req.headers.data["authorization"] = "Bearer " + key;
    return req;
}

// Flip one character of the secret and fix the checksum, so the key is well formed but wrong.
inline auto wrong_secret(const ak::Issued& k) -> std::string {
    auto body = k.key.substr(0, ak::detail::k_body_len);
    body.back() = body.back() == 'A' ? 'B' : 'A';
    return body + ak::detail::checksum(body);
}

inline auto issue_now(KeyDb& d, const ak::NewKey& k) -> ak::Issued {
    W h(d.pool); // released before a guard opens its own (SQLite has one writer)
    return ak::issue(h, k);
}

TEST_CASE("api_keys: an issued key verifies, and only the server's hash is stored", "[auth][db]") {
    if (!KeyDb::available()) {
        SKIP("database not configured");
    }
    KeyDb d;
    W h(d.pool);
    const auto issued = ak::issue(h, {.name = "laptop script", .scopes = {"mail:read"}});
    REQUIRE(issued.key.starts_with("rvk_" + issued.info.id + "_"));
    REQUIRE(ak::well_formed(issued.key));
    const auto stored =
        h.template scalar<std::string>("SELECT secret_hash FROM revet_api_keys WHERE id = ?", issued.info.id);
    REQUIRE(stored.has_value());
    REQUIRE(issued.key.find(stored.value()) == std::string::npos);
    const auto k = ak::verify(h, issued.key, "10.0.0.5");
    REQUIRE(k.has_value());
    REQUIRE(k.value().name == "laptop script");
    REQUIRE(k.value().owner.empty());
    REQUIRE(k.value().has_scope("mail:read"));
    REQUIRE_FALSE(k.value().has_scope("mail:write"));
    REQUIRE(k.value().last_used_ip == "10.0.0.5");
}

TEST_CASE("api_keys: the checksum rejects typos without a lookup", "[auth][db]") {
    if (!KeyDb::available()) {
        SKIP("database not configured");
    }
    KeyDb d;
    W h(d.pool);
    const auto issued = ak::issue(h, {.name = "k", .scopes = {"a"}});
    REQUIRE(issued.key.size() == ak::detail::k_body_len + ak::detail::k_check_len);
    auto typo = issued.key;
    typo.at(20) = typo.at(20) == 'A' ? 'B' : 'A';
    REQUIRE_FALSE(ak::well_formed(typo));
    REQUIRE_FALSE(ak::detail::parse(typo).has_value());
    REQUIRE(ak::detail::crc32("123456789") == 0xCBF43926U); // the standard CRC32 check value

    const auto unchecked = issued.key.substr(0, ak::detail::k_body_len); // no checksum: not a key
    REQUIRE_FALSE(ak::well_formed(unchecked));
    REQUIRE_FALSE(ak::verify(h, unchecked).has_value());
}

TEST_CASE("api_keys: wrong, unknown and malformed keys are refused", "[auth][db]") {
    if (!KeyDb::available()) {
        SKIP("database not configured");
    }
    KeyDb d;
    W h(d.pool);
    const auto issued = ak::issue(h, {.name = "k", .scopes = {"a"}});
    REQUIRE_FALSE(ak::verify(h, wrong_secret(issued)).has_value());
    const std::string unknown_body = "rvk_000000000000_" + std::string(ak::detail::k_secret_len, 'x');
    REQUIRE_FALSE(ak::verify(h, unknown_body + ak::detail::checksum(unknown_body)).has_value());
    REQUIRE_FALSE(ak::verify(h, "").has_value());
    REQUIRE_FALSE(ak::verify(h, "Bearer nonsense").has_value());
    REQUIRE_FALSE(ak::verify(h, issued.key.substr(0, 20)).has_value());
    REQUIRE_FALSE(ak::verify(h, issued.key + "x").has_value());
}

TEST_CASE("api_keys: revoked and expired keys stop working", "[auth][db]") {
    if (!KeyDb::available()) {
        SKIP("database not configured");
    }
    KeyDb d;
    W h(d.pool);
    const auto a = ak::issue(h, {.name = "revoke me", .scopes = {"a"}});
    REQUIRE(ak::revoke(h, a.info.id));
    REQUIRE_FALSE(ak::revoke(h, a.info.id));
    REQUIRE_FALSE(ak::verify(h, a.key).has_value());

    const long long now = 1'800'000'000;
    const auto b = ak::issue(h, {.name = "short", .scopes = {"a"}, .expires_at = now + 60}, now);
    REQUIRE(ak::verify(h, b.key, "", now + 30).has_value());
    REQUIRE_FALSE(ak::verify(h, b.key, "", now + 61).has_value());
    REQUIRE(ak::list(h).size() == 2);
}

TEST_CASE("api_keys: keys belong to the app or to one user", "[auth][db]") {
    if (!KeyDb::available()) {
        SKIP("database not configured");
    }
    KeyDb d;
    W h(d.pool);
    const auto app = ak::issue(h, {.name = "app", .scopes = {"a"}});
    const auto alice = ak::issue(h, {.name = "alice phone", .scopes = {"a"}, .owner = "user-alice"});
    const auto bob = ak::issue(h, {.name = "bob laptop", .scopes = {"a"}, .owner = "user-bob"});
    REQUIRE(ak::list(h).size() == 3);
    REQUIRE(ak::list(h, "").size() == 1);
    const auto alices = ak::list(h, "user-alice");
    REQUIRE(alices.size() == 1);
    REQUIRE(alices.front().id == alice.info.id);
    REQUIRE(ak::verify(h, alice.key).value().owner == "user-alice");

    REQUIRE_FALSE(ak::revoke(h, alice.info.id, "user-bob")); // not bob's to revoke
    REQUIRE_FALSE(ak::revoke(h, alice.info.id, ""));
    REQUIRE(ak::verify(h, alice.key).has_value());
    REQUIRE(ak::revoke(h, alice.info.id, "user-alice"));
    REQUIRE(ak::revoke(h, bob.info.id)); // no owner given: any key (admin use)
    REQUIRE(ak::verify(h, app.key).has_value());
}

TEST_CASE("api_keys: require() gives 401, 403 or passes, and exposes the key", "[auth][db]") {
    if (!KeyDb::available()) {
        SKIP("database not configured");
    }
    KeyDb d;
    const auto reader = issue_now(d, {.name = "reader", .scopes = {"mail:read"}});
    const auto admin = issue_now(d, {.name = "admin", .scopes = {"*"}, .owner = "user-1"});
    const auto guard = ak::require(d.open(), "mail:write");

    web::Request none;
    none.path = web::Url("/api/thing");
    REQUIRE(call(guard, none).status == web::status::unauthorized);
    REQUIRE(call(guard, bearer("rvk_nope", "10.1.0.1")).status == web::status::unauthorized);
    REQUIRE(call(guard, bearer(reader.key, "10.1.0.1")).status == web::status::forbidden);

    const auto ok =
        guard(bearer(admin.key, "10.1.0.1"), [] -> web::Response { return web::to_response(ak::principal().owner); });
    REQUIRE(ok.status == web::status::ok);
    REQUIRE(ok.body == "user-1");
}

TEST_CASE("api_keys: a client sending bad keys gets 429; cached good keys keep working", "[auth][db]") {
    if (!KeyDb::available()) {
        SKIP("database not configured");
    }
    KeyDb d;
    const auto good = issue_now(d, {.name = "good", .scopes = {"a"}});
    const auto other = issue_now(d, {.name = "target of bad guesses", .scopes = {"a"}});
    const auto fresh = issue_now(d, {.name = "not yet used", .scopes = {"a"}});
    int opens = 0;
    const auto guard = ak::require(
        [&] -> W {
            ++opens;
            return d.handle();
        },
        "a", {.max_failures = 3});
    const std::string ip = "10.2.0.1";
    REQUIRE(call(guard, bearer(good.key, ip)).status == web::status::ok); // now cached
    for (int i = 0; i < 3; ++i) {
        REQUIRE(call(guard, bearer(wrong_secret(other), ip)).status == web::status::unauthorized);
    }
    const int opens_before = opens;
    const auto limited = call(guard, bearer(wrong_secret(other), ip));
    REQUIRE(limited.status == web::status::too_many_requests);
    REQUIRE(limited.headers.data.contains("Retry-After"));
    REQUIRE(call(guard, bearer("garbage", ip)).status == web::status::too_many_requests);
    REQUIRE(call(guard, bearer(fresh.key, ip)).status == web::status::too_many_requests); // uncached: no lookup
    REQUIRE(opens == opens_before);                                                       // no database while limited
    REQUIRE(call(guard, bearer(good.key, ip)).status == web::status::ok);
    REQUIRE(call(guard, bearer(fresh.key, "10.2.0.2")).status == web::status::ok); // other clients unaffected

    const auto unlimited = ak::require(d.open(), "a", {.max_failures = 0});
    for (int i = 0; i < 20; ++i) {
        REQUIRE(call(unlimited, bearer("garbage", "10.2.0.3")).status == web::status::unauthorized);
    }
}

TEST_CASE("api_keys: a legacy env token works only while its variable is set", "[auth][db]") {
    if (!KeyDb::available()) {
        SKIP("database not configured");
    }
    KeyDb d;
    const auto guard = ak::require(d.open(), "mail:read", {.legacy_env = "REVET_TEST_LEGACY_TOKEN"});
    ::unsetenv("REVET_TEST_LEGACY_TOKEN");
    REQUIRE(call(guard, bearer("old-shared-secret", "10.3.0.1")).status == web::status::unauthorized);
    ::setenv("REVET_TEST_LEGACY_TOKEN", "old-shared-secret", 1);
    REQUIRE(call(guard, bearer("old-shared-secret", "10.3.0.1")).status == web::status::ok);
    REQUIRE(call(guard, bearer("old-shared-secreT", "10.3.0.1")).status == web::status::unauthorized);
    ::setenv("REVET_TEST_LEGACY_TOKEN", "", 1);
    REQUIRE(call(guard, bearer("", "10.3.0.1")).status == web::status::unauthorized);
    ::unsetenv("REVET_TEST_LEGACY_TOKEN");
}

TEST_CASE("api_keys: query_param is read only when enabled", "[auth][db]") {
    if (!KeyDb::available()) {
        SKIP("database not configured");
    }
    KeyDb d;
    const auto k = issue_now(d, {.name = "shortcut", .scopes = {"a"}});
    web::Request req;
    req.path = web::Url("/api/thing");
    req.peer_ip = "10.4.0.1";
    req.query.data["key"] = k.key;
    REQUIRE(call(ak::require(d.open(), "a"), req).status == web::status::unauthorized);
    REQUIRE(call(ak::require(d.open(), "a", {.query_param = "key"}), req).status == web::status::ok);
}

TEST_CASE("api_keys: handle() and manage() create, show once, and revoke within the page's owner", "[auth][db]") {
    if (!KeyDb::available()) {
        SKIP("database not configured");
    }
    KeyDb d;
    W h(d.pool);
    const auto other = ak::issue(h, {.name = "someone else's", .scopes = {"mail:read"}, .owner = "user-2"});
    const ak::Page page{.action = "/settings/api-keys",
                        .scopes = {{.name = "mail:read", .label = "Read"}, {.name = "mail:write", .label = "Write"}},
                        .owner = "user-1"};
    web::Request req;
    req.method = web::Method::POST;
    req.form.data["ak_action"] = "create";
    req.form.data["ak_name"] = "phone";
    req.form.data["ak_scope_mail:read"] = "on";
    const auto done = ak::handle(req, h, page);
    REQUIRE(done.issued.has_value());
    const auto& issued = done.issued.value();
    REQUIRE(issued.info.scopes == std::vector<std::string>{"mail:read"});
    REQUIRE(issued.info.owner == "user-1");
    const auto html = ak::manage(req, h, page, done).str;
    REQUIRE(html.find(issued.key) != std::string::npos); // shown once, on this response
    REQUIRE(html.find("someone else") == std::string::npos);
    // Strict CSP blocks inline handlers: the revoke confirm must be a data attribute.
    REQUIRE(html.find("onclick") == std::string::npos);
    const auto later = ak::manage(req, h, page).str;
    REQUIRE(later.find(issued.key) == std::string::npos); // never again
    REQUIRE(later.find("onclick") == std::string::npos);
    REQUIRE(later.find("data-confirm=") != std::string::npos);
    REQUIRE(later.find(issued.info.id) != std::string::npos);

    web::Request rev;
    rev.method = web::Method::POST;
    rev.form.data["ak_action"] = "revoke";
    rev.form.data["ak_id"] = other.info.id;
    REQUIRE(ak::handle(rev, h, page).error); // another user's key
    REQUIRE(ak::verify(h, other.key).has_value());
    rev.form.data["ak_id"] = issued.info.id;
    REQUIRE_FALSE(ak::handle(rev, h, page).error);
    REQUIRE_FALSE(ak::verify(h, issued.key).has_value());

    web::Request empty_scopes;
    empty_scopes.method = web::Method::POST;
    empty_scopes.form.data["ak_action"] = "create";
    empty_scopes.form.data["ak_name"] = "nothing";
    REQUIRE(ak::handle(empty_scopes, h, page).error);

    web::Request bad_days = req;
    bad_days.form.data["ak_days"] = "-5";
    REQUIRE(ak::handle(bad_days, h, page).error);
    bad_days.form.data["ak_days"] = "9999";
    REQUIRE(ak::handle(bad_days, h, page).error);
}

TEST_CASE("api_keys: a checked key is served from memory; revoke and cache_ttl apply", "[auth][db]") {
    if (!KeyDb::available()) {
        SKIP("database not configured");
    }
    KeyDb d;
    const auto k = issue_now(d, {.name = "cached", .scopes = {"a"}});
    int opens = 0;
    const auto opener = [&] -> W {
        ++opens;
        return d.handle();
    };
    const auto guard = ak::require(opener, "a");
    REQUIRE(call(guard, bearer(k.key, "10.5.0.1")).status == web::status::ok);
    REQUIRE(opens == 1);
    for (int i = 0; i < 5; ++i) {
        REQUIRE(call(guard, bearer(k.key, "10.5.0.1")).status == web::status::ok);
    }
    REQUIRE(opens == 1);
    REQUIRE(call(guard, bearer(wrong_secret(k), "10.5.0.1")).status == web::status::unauthorized);
    REQUIRE(opens == 1);

    const auto uncached = ak::require(opener, "a", {.cache_ttl = 0});
    REQUIRE(call(uncached, bearer(k.key, "10.5.0.1")).status == web::status::ok);
    REQUIRE(call(uncached, bearer(k.key, "10.5.0.1")).status == web::status::ok);
    REQUIRE(opens == 3);

    {
        W h(d.pool);
        REQUIRE(ak::revoke(h, k.info.id));
    }
    REQUIRE(call(guard, bearer(k.key, "10.5.0.1")).status == web::status::unauthorized);
}

} // namespace api_keys_test
