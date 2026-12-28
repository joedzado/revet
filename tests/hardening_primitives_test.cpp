#include <catch2/catch_test_macros.hpp>

#include <revet/c_api.hpp>
#include <revet/crypto.hpp>
#include <revet/ctre.hpp>
#include <revet/env.hpp>
#include <revet/form.hpp>
#include <revet/html.hpp>
#include <revet/proc.hpp>
#include <revet/security.hpp>

#include <cstdlib>
#include <fcntl.h>
#include <unistd.h>
#include <vector>

TEST_CASE("c_api::non_null_cstr never returns nullptr for empty string_view") {
    const std::string_view empty;
    REQUIRE(empty.data() == nullptr);
    const char* p = web::c_api::non_null_cstr(empty);
    REQUIRE(p != nullptr);
    REQUIRE(*p == '\0');

    const std::string_view hello = "hello";
    REQUIRE(web::c_api::non_null_cstr(hello) == hello.data());
}

TEST_CASE("c_api::UniqueFd manages POSIX descriptors with move semantics") {
    std::array<int, 2> fds{-1, -1};
    REQUIRE(::pipe(fds.data()) == 0);
    const int rfd = fds[0];
    const int wfd = fds[1];
    {
        web::c_api::UniqueFd r(rfd);
        web::c_api::UniqueFd w(wfd);
        REQUIRE(r.valid());
        REQUIRE(w.valid());
        const web::c_api::UniqueFd r2 = std::move(r);
        // NOLINTNEXTLINE(bugprone-use-after-move): explicitly verifying moved-from UniqueFd is empty
        REQUIRE(!r.valid());
        REQUIRE(r2.get() == rfd);
        const int released = w.release();
        REQUIRE(!w.valid());
        REQUIRE(released == wfd);
        ::close(released);
    }
    // rfd was closed when r2 left scope
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg)
    REQUIRE(::fcntl(rfd, F_GETFD) == -1);
}

TEST_CASE("crypto::hmac_sha256_hex matches RFC 4231 test vector") {
    REQUIRE(web::crypto::hmac_sha256_hex("Jefe", "what do ya want for nothing?") ==
            "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843");
}

TEST_CASE("security::is_safe_outbound_url blocks SSRF targets") {
    REQUIRE(web::security::is_safe_outbound_url("https://hooks.example.com/events"));
    REQUIRE(web::security::is_safe_outbound_url("http://93.184.216.34/hook"));
    REQUIRE(!web::security::is_safe_outbound_url("file:///etc/passwd"));
    REQUIRE(!web::security::is_safe_outbound_url("https://user:pass@example.com/hook"));
    REQUIRE(!web::security::is_safe_outbound_url("http://localhost:8080/hook"));
    REQUIRE(!web::security::is_safe_outbound_url("http://127.0.0.1/hook"));
    REQUIRE(!web::security::is_safe_outbound_url("http://10.0.0.1/hook"));
    REQUIRE(!web::security::is_safe_outbound_url("http://169.254.169.254/latest/meta-data/"));
    REQUIRE(!web::security::is_safe_outbound_url("http://192.168.1.1/hook"));
    REQUIRE(!web::security::is_safe_outbound_url("http://[::1]/hook"));
    REQUIRE(!web::security::is_safe_outbound_url("http://[::ffff:127.0.0.1]/hook"));
    REQUIRE(!web::security::is_safe_outbound_url("http://2130706433/hook"));
    REQUIRE(!web::security::is_safe_outbound_url("http://0x7f000001/hook"));
    REQUIRE(!web::security::is_safe_outbound_url("http://127.1/hook"));
    REQUIRE(!web::security::is_safe_outbound_url("http://localhost./hook"));
    REQUIRE(!web::security::is_safe_outbound_url("http://foo.internal./hook"));
    REQUIRE(!web::security::is_safe_outbound_url("http://[fe80::1%25eth0]/hook"));
    REQUIRE(!web::security::is_safe_outbound_url("http://[64:ff9b::127.0.0.1]/hook"));
    REQUIRE(!web::security::is_safe_outbound_url("http://198.18.0.1/hook"));
    REQUIRE(!web::security::is_safe_outbound_url("http://127.0.0.1\\evil.com/"));
    REQUIRE(web::security::is_safe_outbound_url("http://127.0.0.1:8080/hook", true));
}

TEST_CASE("env helpers parse strings, flags, ints, and ports safely") {
    ::setenv("REVET_TEST_STR", "hello", 1);
    ::setenv("REVET_TEST_FLAG_T", "YES", 1);
    ::setenv("REVET_TEST_FLAG_F", "off", 1);
    ::setenv("REVET_TEST_NUM_OK", "42", 1);
    ::setenv("REVET_TEST_NUM_BAD", "42abc", 1);
    ::setenv("REVET_TEST_PORT_BAD", "99999", 1);

    REQUIRE(web::env::str("REVET_TEST_STR", "fallback") == "hello");
    REQUIRE(web::env::str("REVET_TEST_UNSET", "fallback") == "fallback");
    REQUIRE(web::env::flag("REVET_TEST_FLAG_T", false));
    REQUIRE(!web::env::flag("REVET_TEST_FLAG_F", true));
    REQUIRE(web::env::num<int>("REVET_TEST_NUM_OK", 0) == 42);
    REQUIRE(web::env::num<int>("REVET_TEST_NUM_BAD", 7) == 7);
    REQUIRE(web::env::port("REVET_TEST_PORT_BAD", 3000) == 3000);

    ::unsetenv("REVET_TEST_STR");
    ::unsetenv("REVET_TEST_FLAG_T");
    ::unsetenv("REVET_TEST_FLAG_F");
    ::unsetenv("REVET_TEST_NUM_OK");
    ::unsetenv("REVET_TEST_NUM_BAD");
    ::unsetenv("REVET_TEST_PORT_BAD");
}

TEST_CASE("crypto sha256_hex, random_hex, and base64 round-trip") {
    REQUIRE(web::crypto::sha256_hex("abc") == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    const auto rnd = web::crypto::random_hex(16);
    REQUIRE(rnd.size() == 32);
    REQUIRE(web::crypto::base64_encode("hello", true) == "aGVsbG8=");
    REQUIRE(web::crypto::base64_encode("hello", false) == "aGVsbG8");
    REQUIRE(web::crypto::base64_decode("aGVsbG8=", true) == "hello");
    REQUIRE(web::crypto::base64_decode("aGVsbG8", false) == "hello");
    REQUIRE(!web::crypto::base64_decode("!!!invalid!!!", true).has_value());
}

TEST_CASE("html::join concatenates nodes without extra copies and regex helpers match case-insensitively") {
    std::vector<html::Node> items;
    items.emplace_back(html::li{"a"});
    items.emplace_back(html::li{"b"});
    const auto joined = html::join(items);
    REQUIRE(joined.str == "<li>a</li><li>b</li>");

    REQUIRE(revet::regex::icase_search<R"(\binterest\b)">("Monthly INTEREST Payment"));
    REQUIRE(!revet::regex::icase_search<R"(\binterest\b)">("Disinterested"));
    REQUIRE(revet::regex::icase_match<"^(vmfxx|spaxx)$">("SPAXX"));
}

TEST_CASE("proc::run captures stdout, enforces timeout and max_output_bytes") {
    const auto ok = web::proc::run({"/bin/echo", "revet-ok"});
    REQUIRE(ok.ok());
    REQUIRE(ok.out == "revet-ok\n");

    const auto capped = web::proc::run({"/bin/sh", "-c", "printf '%0200d' 0"}, {.max_output_bytes = 32});
    REQUIRE(!capped.ok());
    REQUIRE(capped.truncated);

    const auto timed = web::proc::run({"/bin/sleep", "2"}, {.timeout = std::chrono::milliseconds(50)});
    REQUIRE(!timed.ok());
    REQUIRE(timed.timed_out);
}

TEST_CASE("proc::run overrides existing environment variables via extra_env") {
    ::setenv("REVET_PROC_OVERRIDE_TEST", "old-val", 1);
    const auto res = web::proc::run(
        {"/usr/bin/printenv", "REVET_PROC_OVERRIDE_TEST"},
        {.extra_env = {"REVET_PROC_OVERRIDE_TEST=new-val"}});
    ::unsetenv("REVET_PROC_OVERRIDE_TEST");
    REQUIRE(res.ok());
    REQUIRE(res.out == "new-val\n");
}

TEST_CASE("revet::Email regex compiles and validates addresses") {
    REQUIRE(static_cast<bool>(sceptre::match<revet::Email::regex_pattern>("alice+tag@sub-domain.example.com")));
    REQUIRE(!static_cast<bool>(sceptre::match<revet::Email::regex_pattern>("not-an-email")));
}
