// Tests for web::user — user id validation, loopback checks, request-scoped
// identity middleware, API-key owner integration, and per-user data directories.
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <revet/auth/api_keys.hpp>
#include <revet/multi_user.hpp>
#include <revet/rate_limit.hpp>
#include <stdexcept>
#include <string>
#include <sys/stat.h>

namespace fs = std::filesystem;
namespace wu = web::user;

namespace {

struct ContextReset {
    ContextReset() {
        web::Context::current().reset();
    }
    ~ContextReset() {
        web::Context::current().reset();
    }
    ContextReset(const ContextReset&) = delete;
    auto operator=(const ContextReset&) -> ContextReset& = delete;
    ContextReset(ContextReset&&) = delete;
    auto operator=(ContextReset&&) -> ContextReset& = delete;
};

struct TempDir {
    fs::path path;
    explicit TempDir(std::string_view prefix) {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path = fs::temp_directory_path() / (std::string(prefix) + "-" + std::to_string(stamp));
        fs::remove_all(path);
        fs::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
    TempDir(const TempDir&) = delete;
    auto operator=(const TempDir&) -> TempDir& = delete;
    TempDir(TempDir&&) = delete;
    auto operator=(TempDir&&) -> TempDir& = delete;
};

struct ScopedEnv {
    std::string name;
    explicit ScopedEnv(std::string var, const char* value) : name(std::move(var)) {
        if (value != nullptr) {
            setenv(name.c_str(), value, 1);
        } else {
            unsetenv(name.c_str());
        }
    }
    ~ScopedEnv() {
        unsetenv(name.c_str());
    }
    ScopedEnv(const ScopedEnv&) = delete;
    auto operator=(const ScopedEnv&) -> ScopedEnv& = delete;
    ScopedEnv(ScopedEnv&&) = delete;
    auto operator=(ScopedEnv&&) -> ScopedEnv& = delete;
};

struct ScopedTrustedProxies {
    web::rate_limit::TrustedProxies saved;
    explicit ScopedTrustedProxies(std::string_view list) : saved(web::rate_limit::trusted_proxies()) {
        web::rate_limit::trusted_proxies() = web::rate_limit::TrustedProxies(list);
    }
    // NOLINTNEXTLINE(bugprone-exception-escape): test fixture restores global proxy list
    ~ScopedTrustedProxies() {
        web::rate_limit::trusted_proxies() = std::move(saved);
    }
    ScopedTrustedProxies(const ScopedTrustedProxies&) = delete;
    auto operator=(const ScopedTrustedProxies&) -> ScopedTrustedProxies& = delete;
    ScopedTrustedProxies(ScopedTrustedProxies&&) = delete;
    auto operator=(ScopedTrustedProxies&&) -> ScopedTrustedProxies& = delete;
};

auto make_req(std::string path, std::string peer = "127.0.0.1", std::string user_header = {}) -> web::Request {
    web::Request req;
    req.method = web::Method::GET;
    req.path = web::Url(std::move(path));
    req.peer_ip = std::move(peer);
    if (!user_header.empty()) {
        req.headers.data["remote-user"] = std::move(user_header);
    }
    return req;
}

auto run(const web::Middleware& mw, const web::Request& req, std::string* seen_user = nullptr, bool* reached = nullptr)
    -> web::Response {
    return web::dispatch(req,
                         [&](const web::Request&) -> web::Response {
                             if (reached != nullptr) {
                                 *reached = true;
                             }
                             if (seen_user != nullptr) {
                                 if (const auto u = wu::current_opt()) {
                                     *seen_user = std::string(*u);
                                 } else {
                                     seen_user->clear();
                                 }
                             }
                             return {.body = "ok", .status = web::status::ok};
                         },
                         {mw});
}

auto mode_of(const fs::path& p) -> mode_t {
    struct stat st{};
    REQUIRE(stat(p.c_str(), &st) == 0);
    return st.st_mode & 0777U;
}

} // namespace

TEST_CASE("is_valid_id: accepts lowercase safe identifiers", "[multi_user]") {
    REQUIRE(wu::is_valid_id("a"));
    REQUIRE(wu::is_valid_id("0"));
    REQUIRE(wu::is_valid_id("alice"));
    REQUIRE(wu::is_valid_id("alice-1"));
    REQUIRE(wu::is_valid_id("user_2.name"));
    REQUIRE(wu::is_valid_id(std::string(64, 'z')));
}

TEST_CASE("is_valid_id: rejects unsafe, uppercase, traversal, and oversized ids", "[multi_user]") {
    REQUIRE_FALSE(wu::is_valid_id(""));
    REQUIRE_FALSE(wu::is_valid_id(std::string(65, 'a')));
    REQUIRE_FALSE(wu::is_valid_id("Alice"));
    REQUIRE_FALSE(wu::is_valid_id("ALICE"));
    REQUIRE_FALSE(wu::is_valid_id("a/b"));
    REQUIRE_FALSE(wu::is_valid_id("a\\b"));
    REQUIRE_FALSE(wu::is_valid_id(".."));
    REQUIRE_FALSE(wu::is_valid_id("a..b"));
    REQUIRE_FALSE(wu::is_valid_id(".alice"));
    REQUIRE_FALSE(wu::is_valid_id("alice."));
    REQUIRE_FALSE(wu::is_valid_id("-alice"));
    REQUIRE_FALSE(wu::is_valid_id("alice-"));
    REQUIRE_FALSE(wu::is_valid_id("_alice"));
    REQUIRE_FALSE(wu::is_valid_id("alice_"));
    REQUIRE_FALSE(wu::is_valid_id("alice bob"));
    REQUIRE_FALSE(wu::is_valid_id("alice\n"));
    REQUIRE_FALSE(wu::is_valid_id("alice\tb"));
    REQUIRE_FALSE(wu::is_valid_id(std::string_view("ali\0ce", 6)));
    REQUIRE_FALSE(wu::is_valid_id("caf\xc3\xa9"));
}

TEST_CASE("resolve_owner: handles literal, empty, env:, and invalid values", "[multi_user]") {
    REQUIRE(wu::resolve_owner("").empty());
    REQUIRE(wu::resolve_owner("alice") == "alice");
    REQUIRE(wu::resolve_owner("env:").empty());
    REQUIRE_THROWS_AS(wu::resolve_owner("Alice"), std::invalid_argument);
    REQUIRE_THROWS_AS(wu::resolve_owner("../root"), std::invalid_argument);

    {
        const ScopedEnv unset("REVET_TEST_OWNER_UNSET", nullptr);
        REQUIRE(wu::resolve_owner("env:REVET_TEST_OWNER_UNSET").empty());
    }
    {
        const ScopedEnv empty("REVET_TEST_OWNER_EMPTY", "");
        REQUIRE(wu::resolve_owner("env:REVET_TEST_OWNER_EMPTY").empty());
    }
    {
        const ScopedEnv ok("REVET_TEST_OWNER_OK", "owner-1");
        REQUIRE(wu::resolve_owner("env:REVET_TEST_OWNER_OK") == "owner-1");
    }
    {
        const ScopedEnv bad("REVET_TEST_OWNER_BAD", "BadOwner");
        REQUIRE_THROWS_AS(wu::resolve_owner("env:REVET_TEST_OWNER_BAD"), std::invalid_argument);
    }
}

TEST_CASE("is_loopback_ip: validates IPv4, IPv6, brackets, and mapped loopback", "[multi_user]") {
    REQUIRE(wu::is_loopback_ip("127.0.0.1"));
    REQUIRE(wu::is_loopback_ip("127.42.0.99"));
    REQUIRE(wu::is_loopback_ip("127.255.255.255"));
    REQUIRE(wu::is_loopback_ip("[127.0.0.1]"));
    REQUIRE(wu::is_loopback_ip("::1"));
    REQUIRE(wu::is_loopback_ip("[::1]"));
    REQUIRE(wu::is_loopback_ip("0:0:0:0:0:0:0:1"));
    REQUIRE(wu::is_loopback_ip("::ffff:127.0.0.1"));
    REQUIRE(wu::is_loopback_ip("::FFFF:127.1.2.3"));
    REQUIRE(wu::is_loopback_ip("[::ffff:127.0.0.1]"));
    REQUIRE(wu::is_loopback_ip("::ffff:7f00:1"));

    REQUIRE_FALSE(wu::is_loopback_ip(""));
    REQUIRE_FALSE(wu::is_loopback_ip("127.0.0.256"));
    REQUIRE_FALSE(wu::is_loopback_ip("127.0.0.01"));
    REQUIRE_FALSE(wu::is_loopback_ip("127.0.0"));
    REQUIRE_FALSE(wu::is_loopback_ip("127.0.0.1."));
    REQUIRE_FALSE(wu::is_loopback_ip("127.0.0.1.2"));
    REQUIRE_FALSE(wu::is_loopback_ip("127..0.1"));
    REQUIRE_FALSE(wu::is_loopback_ip("128.0.0.1"));
    REQUIRE_FALSE(wu::is_loopback_ip("10.0.0.1"));
    REQUIRE_FALSE(wu::is_loopback_ip("203.0.113.1"));
    REQUIRE_FALSE(wu::is_loopback_ip("::2"));
    REQUIRE_FALSE(wu::is_loopback_ip("::ffff:192.168.1.1"));
    REQUIRE_FALSE(wu::is_loopback_ip("127.0.0.1 "));
    REQUIRE_FALSE(wu::is_loopback_ip("[127.0.0.1"));
    REQUIRE_FALSE(wu::is_loopback_ip("not-an-ip"));
    REQUIRE_FALSE(wu::is_loopback_ip(std::string_view("127.0.0.1\0x", 11)));
}

TEST_CASE("ScopedUser: nested scopes and exception safety", "[multi_user]") {
    const ContextReset reset;
    REQUIRE_FALSE(wu::current_opt().has_value());
    REQUIRE_THROWS_AS(wu::current(), std::runtime_error);
    REQUIRE_THROWS_AS(wu::ScopedUser("Invalid"), std::invalid_argument);
    REQUIRE_FALSE(wu::current_opt().has_value());

    {
        const wu::ScopedUser outer("alice");
        REQUIRE(wu::current() == "alice");
        {
            const wu::ScopedUser inner("bob");
            REQUIRE(wu::current() == "bob");
        }
        REQUIRE(wu::current() == "alice");

        REQUIRE_THROWS_AS(
            [&] -> void {
                const wu::ScopedUser failing("carol");
                REQUIRE(wu::current() == "carol");
                throw std::runtime_error("boom");
            }(),
            std::runtime_error);
        REQUIRE(wu::current() == "alice");
    }
    REQUIRE_FALSE(wu::current_opt().has_value());
}

TEST_CASE("identify: accepts loopback header, trims whitespace, ignores spoofed peer", "[multi_user]") {
    const ContextReset reset;
    const auto mw = wu::identify();

    // Anonymous allowed.
    std::string seen = "unset";
    bool reached = false;
    auto resp = run(mw, make_req("/home"), &seen, &reached);
    REQUIRE(resp.status == 200);
    REQUIRE(reached);
    REQUIRE(seen.empty());

    // Loopback with whitespace around user id.
    reached = false;
    resp = run(mw, make_req("/home", "127.0.0.1", "  alice \t"), &seen, &reached);
    REQUIRE(resp.status == 200);
    REQUIRE(reached);
    REQUIRE(seen == "alice");
    REQUIRE_FALSE(wu::current_opt().has_value());

    // Spoofed header from non-loopback ignored.
    reached = false;
    resp = run(mw, make_req("/home", "203.0.113.5", "alice"), &seen, &reached);
    REQUIRE(resp.status == 200);
    REQUIRE(reached);
    REQUIRE(seen.empty());

    // Empty peer fails closed.
    reached = false;
    resp = run(mw, make_req("/home", "", "alice"), &seen, &reached);
    REQUIRE(resp.status == 200);
    REQUIRE(reached);
    REQUIRE(seen.empty());
}

TEST_CASE("identify: allow_empty_peer_for_tests and trust flags", "[multi_user]") {
    const ContextReset reset;
    std::string seen;

    const auto mw_empty_ok = wu::identify({.allow_empty_peer_for_tests = true});
    REQUIRE(run(mw_empty_ok, make_req("/home", "", "alice"), &seen).status == 200);
    REQUIRE(seen == "alice");

    const auto mw_no_loopback = wu::identify({.trust_loopback = false});
    REQUIRE(run(mw_no_loopback, make_req("/home", "127.0.0.1", "alice"), &seen).status == 200);
    REQUIRE(seen.empty());

    const auto mw_mixed_header = wu::identify({.header = "X-Auth-User"});
    web::Request req;
    req.path = "/home";
    req.peer_ip = "::1";
    req.headers.data["x-auth-user"] = "bob";
    REQUIRE(run(mw_mixed_header, req, &seen).status == 200);
    REQUIRE(seen == "bob");
}

TEST_CASE("identify: trusts configured proxies when enabled", "[multi_user]") {
    const ContextReset reset;
    const ScopedTrustedProxies tp("10.0.0.0/8");
    std::string seen;

    const auto mw_trust = wu::identify({.trust_loopback = false, .trust_configured_proxies = true});
    REQUIRE(run(mw_trust, make_req("/home", "10.2.3.4", "alice"), &seen).status == 200);
    REQUIRE(seen == "alice");

    REQUIRE(run(mw_trust, make_req("/home", "192.0.2.1", "alice"), &seen).status == 200);
    REQUIRE(seen.empty());

    const auto mw_no_proxy = wu::identify({.trust_loopback = false, .trust_configured_proxies = false});
    REQUIRE(run(mw_no_proxy, make_req("/home", "10.2.3.4", "alice"), &seen).status == 200);
    REQUIRE(seen.empty());
}

TEST_CASE("identify: malformed header from trusted proxy returns 400", "[multi_user]") {
    const ContextReset reset;
    const auto mw = wu::identify();
    bool reached = false;

    auto page_resp = run(mw, make_req("/home", "127.0.0.1", "BadUser"), nullptr, &reached);
    REQUIRE_FALSE(reached);
    REQUIRE(page_resp.status == 400);
    REQUIRE(page_resp.content_type == "text/plain; charset=utf-8");

    auto api_resp = run(mw, make_req("/api/v1/items", "127.0.0.1", "../evil"), nullptr, &reached);
    REQUIRE_FALSE(reached);
    REQUIRE(api_resp.status == 400);
    REQUIRE(api_resp.content_type == "application/json");
    REQUIRE(api_resp.body.contains("error"));

    auto ws_resp = run(mw, make_req("/api/v1/items", "127.0.0.1", "   "), nullptr, &reached);
    REQUIRE_FALSE(reached);
    REQUIRE(ws_resp.status == 400);
}

TEST_CASE("identify: keeps existing context user without overwriting", "[multi_user]") {
    const ContextReset reset;
    const wu::ScopedUser pre("outer");
    std::string seen;
    const auto mw = wu::identify(
        {.resolver = [](const web::Request&) -> std::optional<std::string> { return std::string("inner"); }});
    REQUIRE(run(mw, make_req("/home", "127.0.0.1", "header-user"), &seen).status == 200);
    REQUIRE(seen == "outer");
}

TEST_CASE("require: returns 401 on missing or spoofed user and supports custom callback", "[multi_user]") {
    const ContextReset reset;
    const auto mw = wu::require();
    bool reached = false;

    auto page_resp = run(mw, make_req("/settings"), nullptr, &reached);
    REQUIRE_FALSE(reached);
    REQUIRE(page_resp.status == 401);
    REQUIRE(page_resp.content_type == "text/plain; charset=utf-8");

    auto api_resp = run(mw, make_req("/api/items", "203.0.113.9", "alice"), nullptr, &reached);
    REQUIRE_FALSE(reached);
    REQUIRE(api_resp.status == 401);
    REQUIRE(api_resp.content_type == "application/json");
    REQUIRE(api_resp.body.contains("unauthorized"));

    const auto mw_custom = wu::require(
        {.on_unauthenticated = [](const web::Request&) -> web::Response { return web::redirect("/login"); }});
    auto redir = run(mw_custom, make_req("/settings"), nullptr, &reached);
    REQUIRE_FALSE(reached);
    REQUIRE(redir.status == web::status::see_other);
    REQUIRE(redir.location == "/login");
}

TEST_CASE("require_owner: enforces owner match and fails closed on empty owner", "[multi_user]") {
    const ContextReset reset;
    REQUIRE_THROWS_AS(wu::require_owner("BadOwner"), std::invalid_argument);

    // Empty owner fails closed with 403 even with a valid user header.
    bool reached = false;
    const auto mw_empty = wu::require_owner("");
    auto closed = run(mw_empty, make_req("/admin", "127.0.0.1", "alice"), nullptr, &reached);
    REQUIRE_FALSE(reached);
    REQUIRE(closed.status == 403);

    const ScopedEnv unset("REVET_TEST_REQ_OWNER", nullptr);
    const auto mw_unset = wu::require_owner("env:REVET_TEST_REQ_OWNER");
    REQUIRE(run(mw_unset, make_req("/api/admin", "127.0.0.1", "alice"), nullptr, &reached).status == 403);

    const ScopedEnv set("REVET_TEST_REQ_OWNER", "alice");
    const auto mw_owner = wu::require_owner("env:REVET_TEST_REQ_OWNER");

    // Unauthenticated -> 401.
    REQUIRE(run(mw_owner, make_req("/admin"), nullptr, &reached).status == 401);
    REQUIRE_FALSE(reached);

    // Wrong user -> 403.
    auto forb_page = run(mw_owner, make_req("/admin", "127.0.0.1", "bob"), nullptr, &reached);
    REQUIRE_FALSE(reached);
    REQUIRE(forb_page.status == 403);
    REQUIRE(forb_page.content_type == "text/plain; charset=utf-8");

    auto forb_api = run(mw_owner, make_req("/api/admin", "127.0.0.1", "bob"), nullptr, &reached);
    REQUIRE_FALSE(reached);
    REQUIRE(forb_api.status == 403);
    REQUIRE(forb_api.content_type == "application/json");

    // Matching user -> 200.
    std::string seen;
    auto ok = run(mw_owner, make_req("/admin", "127.0.0.1", "alice"), &seen, &reached);
    REQUIRE(ok.status == 200);
    REQUIRE(reached);
    REQUIRE(seen == "alice");

    // Pre-existing non-owner context user -> 403.
    const wu::ScopedUser pre("bob");
    reached = false;
    REQUIRE(run(mw_owner, make_req("/admin"), nullptr, &reached).status == 403);
    REQUIRE_FALSE(reached);
}

TEST_CASE("custom resolver: takes precedence, falls through on nullopt, rejects invalid", "[multi_user]") {
    const ContextReset reset;
    std::string seen;

    const auto mw_hit = wu::require({.resolver = [](const web::Request& r) -> std::optional<std::string> {
        return r.query.get_view("u").empty() ? std::nullopt : std::optional<std::string>(r.query.get("u"));
    }});

    auto req_hit = make_req("/home", "127.0.0.1", "header-user");
    req_hit.query.data["u"] = "resolved-user";
    REQUIRE(run(mw_hit, req_hit, &seen).status == 200);
    REQUIRE(seen == "resolved-user");

    // Falls through to proxy header when resolver returns nullopt.
    REQUIRE(run(mw_hit, make_req("/home", "127.0.0.1", "header-user"), &seen).status == 200);
    REQUIRE(seen == "header-user");

    // Invalid value returned by resolver gives 400.
    auto req_bad = make_req("/home", "127.0.0.1", "header-user");
    req_bad.query.data["u"] = "Invalid";
    REQUIRE(run(mw_hit, req_bad).status == 400);
}

TEST_CASE("API key owner integration: accepts valid owner, rejects empty or invalid", "[multi_user]") {
    const ContextReset reset;
    auto& states = web::Context::current().states;
    const std::type_index key_type(typeid(web::detail::PrincipalKey<web::auth::api_keys::Key>));
    std::string seen;
    bool reached = false;

    const auto mw = wu::require();

    // Valid owner.
    states[key_type] = web::auth::api_keys::Key{.id = "0123456789ab", .name = "cli", .owner = "alice"};
    REQUIRE(run(mw, make_req("/api/items", "203.0.113.1"), &seen, &reached).status == 200);
    REQUIRE(reached);
    REQUIRE(seen == "alice");

    // Disabled accept_api_key_owner ignores key owner.
    reached = false;
    const auto mw_off = wu::require({.accept_api_key_owner = false});
    REQUIRE(run(mw_off, make_req("/api/items", "203.0.113.1"), nullptr, &reached).status == 401);
    REQUIRE_FALSE(reached);

    // Empty owner does not authenticate under require().
    states[key_type] = web::auth::api_keys::Key{.id = "0123456789ab", .name = "app", .owner = ""};
    REQUIRE(run(mw, make_req("/api/items", "203.0.113.1"), nullptr, &reached).status == 401);
    REQUIRE_FALSE(reached);

    // Invalid owner returns 400.
    states[key_type] = web::auth::api_keys::Key{.id = "0123456789ab", .name = "bad", .owner = "../evil"};
    REQUIRE(run(mw, make_req("/api/items", "203.0.113.1"), nullptr, &reached).status == 400);
    REQUIRE_FALSE(reached);
}

TEST_CASE("data_dir and ensure_data_dir: owner vs isolated user dirs with 0700 perms", "[multi_user]") {
    const ContextReset reset;
    const TempDir tmp("revet-multiuser");
    const fs::path base = tmp.path / "data";

    // Path computation.
    REQUIRE(wu::data_dir("alice", base, "alice") == base);
    REQUIRE(wu::data_dir("bob", base, "alice") == base / "users" / "bob");
    REQUIRE(wu::data_dir("alice", base) == base / "users" / "alice");
    REQUIRE_THROWS_AS(wu::data_dir("../escape", base, "alice"), std::invalid_argument);
    REQUIRE_THROWS_AS(wu::data_dir("Alice", base, "alice"), std::invalid_argument);

    const ScopedEnv owner_env("REVET_TEST_DIR_OWNER", "alice");
    REQUIRE(wu::data_dir("alice", base, "env:REVET_TEST_DIR_OWNER") == base);
    REQUIRE(wu::data_dir("bob", base, "env:REVET_TEST_DIR_OWNER") == base / "users" / "bob");

    // Directory creation and permissions.
    const fs::path bob_dir = wu::ensure_data_dir("bob", base, "env:REVET_TEST_DIR_OWNER");
    REQUIRE(bob_dir == base / "users" / "bob");
    REQUIRE(fs::is_directory(bob_dir));
    REQUIRE(mode_of(base / "users") == 0700);
    REQUIRE(mode_of(bob_dir) == 0700);

    const fs::path alice_dir = wu::ensure_data_dir("alice", base, "env:REVET_TEST_DIR_OWNER");
    REQUIRE(alice_dir == base);
    REQUIRE(fs::is_directory(alice_dir));

    // Context-based helpers.
    REQUIRE_THROWS_AS(wu::current_data_dir(base, "alice"), std::runtime_error);
    REQUIRE_THROWS_AS(wu::ensure_current_data_dir(base, "alice"), std::runtime_error);

    {
        const wu::ScopedUser scope("carol");
        REQUIRE(wu::current_data_dir(base, "alice") == base / "users" / "carol");
        const fs::path carol_dir = wu::ensure_current_data_dir(base, "alice");
        REQUIRE(carol_dir == base / "users" / "carol");
        REQUIRE(fs::is_directory(carol_dir));
        REQUIRE(mode_of(carol_dir) == 0700);
    }
}

TEST_CASE("dev_switcher: disabled by default and ignores untrusted peers", "[multi_user]") {
    const ContextReset reset;
    struct ResetDevSwitch {
        ~ResetDevSwitch() {
            wu::detail::dev_switch_state().active.store(false, std::memory_order_release);
        }
    };
    const ResetDevSwitch rds;
    const ScopedEnv off("REVET_DEV_USER_SWITCH", nullptr);
    const wu::DevSwitchOptions opts{};

    web::Request req = make_req("/home", "127.0.0.1", "alice");
    req.cookies.data["revet_dev_user"] = "bob";
    std::string seen;
    REQUIRE(run(wu::require(), req, &seen).status == 200);
    REQUIRE(seen == "alice");

    // Even when enabled, untrusted peer cannot use dev_switcher cookie or POST endpoint.
    const ScopedEnv on("REVET_DEV_USER_SWITCH", "1");
    wu::detail::dev_switch_state().opts = opts;
    wu::detail::dev_switch_state().active.store(true, std::memory_order_release);

    web::Request untrusted = make_req("/home", "203.0.113.9");
    untrusted.cookies.data["revet_dev_user"] = "bob";
    REQUIRE(run(wu::identify(), untrusted, &seen).status == 200);
    REQUIRE(seen.empty());

    web::Request untrusted_post = make_req("/_revet/dev-user", "203.0.113.9");
    untrusted_post.method = web::Method::POST;
    untrusted_post.form.data["user"] = "bob";
    REQUIRE(wu::detail::handle_dev_switch_post(untrusted_post, opts).status == 403);
}

TEST_CASE("dev_switcher: switches user on POST, validates ids/redirect, enforces require_owner", "[multi_user]") {
    const ContextReset reset;
    struct ResetDevSwitch {
        ~ResetDevSwitch() {
            wu::detail::dev_switch_state().active.store(false, std::memory_order_release);
        }
    };
    const ResetDevSwitch rds;
    const ScopedEnv on("REVET_DEV_USER_SWITCH", "1");
    const wu::DevSwitchOptions opts{};
    wu::detail::dev_switch_state().opts = opts;
    wu::detail::dev_switch_state().active.store(true, std::memory_order_release);

    // POST valid user + safe redirect.
    web::Request post;
    post.method = web::Method::POST;
    post.path = web::Url("/_revet/dev-user");
    post.peer_ip = "127.0.0.1";
    post.form.data["user"] = "bob";
    post.form.data["rd"] = "/d/1";
    auto resp = wu::detail::handle_dev_switch_post(post, opts);
    REQUIRE(resp.status == web::status::see_other);
    REQUIRE(resp.location == "/d/1");
    REQUIRE(resp.cookies.get_view("revet_dev_user") == "bob");

    // Open redirects rejected (fall back to "/").
    post.form.data["rd"] = "//evil.example/steal";
    auto safe = wu::detail::handle_dev_switch_post(post, opts);
    REQUIRE(safe.status == web::status::see_other);
    REQUIRE(safe.location == "/");

    post.form.data["rd"] = "/\\evil.example/steal";
    auto safe_bs = wu::detail::handle_dev_switch_post(post, opts);
    REQUIRE(safe_bs.status == web::status::see_other);
    REQUIRE(safe_bs.location == "/");

    post.form.data["rd"] = "/\t/evil.example/steal";
    auto safe_tab = wu::detail::handle_dev_switch_post(post, opts);
    REQUIRE(safe_tab.status == web::status::see_other);
    REQUIRE(safe_tab.location == "/");

    // Cross-site and same-site (sibling subdomain) browser POST rejected with 403 (case-insensitive).
    web::Request xsite = post;
    xsite.form.data["rd"] = "/";
    xsite.headers.data["sec-fetch-site"] = "CROSS-SITE";
    REQUIRE(wu::detail::handle_dev_switch_post(xsite, opts).status == 403);
    xsite.headers.data["sec-fetch-site"] = "same-site";
    REQUIRE(wu::detail::handle_dev_switch_post(xsite, opts).status == 403);

    // Invalid user id returns 400.
    post.form.data["user"] = "../evil";
    REQUIRE(wu::detail::handle_dev_switch_post(post, opts).status == 400);

    // Empty user clears cookie.
    post.form.data["user"] = "";
    post.form.data["rd"] = "/";
    auto cleared = wu::detail::handle_dev_switch_post(post, opts);
    REQUIRE(cleared.status == web::status::see_other);
    REQUIRE(cleared.cookies.has("revet_dev_user"));
    REQUIRE(cleared.cookies.get_view("revet_dev_user").empty());

    // Cookie overrides active user BEFORE require() and require_owner().
    web::Request get = make_req("/home", "127.0.0.1", "alice");
    get.cookies.data["revet_dev_user"] = "bob";
    std::string seen;
    REQUIRE(run(wu::require(), get, &seen).status == 200);
    REQUIRE(seen == "bob");
    REQUIRE(run(wu::require_owner("alice"), get, &seen).status == 403);
    REQUIRE(run(wu::require_owner("bob"), get, &seen).status == 200);
}

TEST_CASE("account_menu: renders active user and dev switcher only when enabled", "[multi_user]") {
    const ContextReset reset;
    const web::Request req = make_req("/", "127.0.0.1", "alice");

    // Empty when unauthenticated.
    REQUIRE(wu::account_menu(req).str.empty());

    {
        const wu::ScopedUser scope("alice");
        const ScopedEnv off("REVET_DEV_USER_SWITCH", nullptr);
        const std::string prod_html =
            wu::account_menu(req, {.switch_url = "/switch", .logout_url = "/logout", .dev_users = {"alice", "bob"}})
                .str;
        REQUIRE(prod_html.contains("alice"));
        REQUIRE(prod_html.contains("Switch account"));
        REQUIRE(prod_html.contains("Sign out"));
        REQUIRE_FALSE(prod_html.contains("Switch user (dev)"));
        REQUIRE_FALSE(prod_html.contains("/_revet/dev-user"));

        const ScopedEnv on("REVET_DEV_USER_SWITCH", "1");
        const std::string dev_html =
            wu::account_menu(req, {.switch_url = "/switch", .logout_url = "/logout", .dev_users = {"alice", "bob"}})
                .str;
        REQUIRE(dev_html.contains("Switch user (dev)"));
        REQUIRE(dev_html.contains("/_revet/dev-user"));
        REQUIRE(dev_html.contains("bob"));

        // Untrusted peer must not see dev_users list even when REVET_DEV_USER_SWITCH=1.
        const web::Request untrusted_req = make_req("/", "203.0.113.9", "alice");
        const std::string untrusted_html =
            wu::account_menu(untrusted_req,
                             {.switch_url = "/switch", .logout_url = "/logout", .dev_users = {"alice", "bob"}})
                .str;
        REQUIRE_FALSE(untrusted_html.contains("Switch user (dev)"));
        REQUIRE_FALSE(untrusted_html.contains("bob"));
    }
}

TEST_CASE("ensure_data_dir: rejects symlink at user directory", "[multi_user]") {
    const TempDir dir("symlink");
    const fs::path target = dir.path / "outside";
    fs::create_directories(target);
    fs::create_directories(dir.path / "users");
    fs::create_directory_symlink(target, dir.path / "users" / "mallory");
    REQUIRE_THROWS_AS((void)wu::ensure_data_dir("mallory", dir.path), std::runtime_error);
}
