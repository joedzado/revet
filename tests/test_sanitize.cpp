#include <catch2/catch_test_macros.hpp>
#include <revet/sanitize.hpp>

// ── safe_url ──────────────────────────────────────────────────────────────────

TEST_CASE("safe_url — passes safe schemes", "[sanitize]") {
    CHECK(sanitize::safe_url("https://example.com") == "https://example.com");
    CHECK(sanitize::safe_url("http://example.com") == "http://example.com");
    CHECK(sanitize::safe_url("/relative/path") == "/relative/path");
    CHECK(sanitize::safe_url("users/123") == "users/123");
    CHECK(sanitize::safe_url("//example.com") == "//example.com");
    CHECK(sanitize::safe_url("?query=1") == "?query=1");
    CHECK(sanitize::safe_url("#anchor") == "#anchor");
    CHECK(sanitize::safe_url("mailto:a@b.com") == "mailto:a@b.com");
    CHECK(sanitize::safe_url("tel:+123456789") == "tel:+123456789");
    CHECK(sanitize::safe_url("").empty());
}

TEST_CASE("safe_url — blocks javascript: URI", "[sanitize]") {
    CHECK(sanitize::safe_url("javascript:alert(1)") == "#");
    CHECK(sanitize::safe_url("JAVASCRIPT:alert(1)") == "#");
    CHECK(sanitize::safe_url("JavaScript:void(0)") == "#");
}

TEST_CASE("safe_url — blocks other executable schemes", "[sanitize]") {
    CHECK(sanitize::safe_url("data:text/html,<script>") == "#");
    CHECK(sanitize::safe_url("vbscript:msgbox(1)") == "#");
}

TEST_CASE("safe_url — strips leading whitespace before scheme check", "[sanitize]") {
    CHECK(sanitize::safe_url("  javascript:alert(1)") == "#");
    CHECK(sanitize::safe_url("\tjavascript:alert(1)") == "#");
    CHECK(sanitize::safe_url("  https://example.com") == "  https://example.com");
}

// ── url_decode ────────────────────────────────────────────────────────────────

TEST_CASE("url_decode — valid percent-encoding", "[sanitize]") {
    CHECK(sanitize::url_decode("hello%20world") == "hello world");
    CHECK(sanitize::url_decode("a%2Bb") == "a+b");
    CHECK(sanitize::url_decode("%41%42%43") == "ABC");
    CHECK(sanitize::url_decode("+") == " ");
    CHECK(sanitize::url_decode("").empty());
}

TEST_CASE("url_decode — invalid %XX passes through literally, no null byte", "[sanitize]") {
    // %GG is not valid hex — must NOT produce a null byte
    std::string result = sanitize::url_decode("%GG");
    CHECK(result == "%GG");
    CHECK(!result.contains('\0'));

    // truncated sequence at end of string
    CHECK(sanitize::url_decode("%4") == "%4");
    CHECK(sanitize::url_decode("%") == "%");

    // partial valid sequence
    CHECK(sanitize::url_decode("%2") == "%2");
}

// ── Base64 ────────────────────────────────────────────────────────────────────

TEST_CASE("Base64 Encoding/Decoding", "[sanitize]") {
    SECTION("Empty string") {
        REQUIRE(sanitize::base64_encode("").empty());
        REQUIRE(sanitize::base64_decode("").empty());
    }

    SECTION("Basic strings") {
        REQUIRE(sanitize::base64_encode("hello") == "aGVsbG8=");
        REQUIRE(sanitize::base64_decode("aGVsbG8=") == "hello");
    }

    SECTION("Binary data") {
        const std::string binary{"\x00\x01\x02\x03\xFF", 5};
        const std::string encoded = sanitize::base64_encode(binary);
        REQUIRE(sanitize::base64_decode(encoded) == binary);
    }

    SECTION("Rejects non-zero trailing padding bits and malformed padding") {
        REQUIRE(sanitize::base64_decode("aGVsbG9=").empty()); // non-zero low 2 bits
        REQUIRE(sanitize::base64_decode("YR==").empty());     // non-zero low 4 bits
        REQUIRE(sanitize::base64_decode("YQ=a").empty());     // trailing junk after '='
        REQUIRE(sanitize::base64_decode("Zm9v=").empty());    // padding after full group
        REQUIRE(sanitize::base64_decode("Z").empty());        // impossible 1-char tail
        REQUIRE(sanitize::base64_decode("YQ==") == "a");      // canonical 2-pad
        REQUIRE(sanitize::base64_decode("aGVsbG8") == "hello"); // valid unpadded
    }
}

// ── Scanner ───────────────────────────────────────────────────────────────────

TEST_CASE("the HTML special scanner agrees with a byte loop at every length and offset", "[sanitize]") {
    const std::string_view specials = "&<>\"'";
    const auto reference = [&](std::string_view s, size_t pos) -> size_t {
        for (size_t i = pos; i < s.size(); ++i) {
            if (specials.contains(s.at(i))) {
                return i;
            }
        }
        return std::string_view::npos;
    };
    size_t mismatches = 0;
    for (size_t len = 0; len <= 70; ++len) {
        std::string s(len, 'a');
        for (size_t pos = 0; pos <= len; ++pos) {
            mismatches +=
                static_cast<size_t>(sanitize::detail::find_first_html_special_simd(s, pos) != reference(s, pos));
        }
        for (size_t at = 0; at < len; ++at) {
            for (const char special : specials) {
                s.at(at) = special;
                // A second special earlier or later must not change which one is first.
                for (const size_t other : {size_t{0}, len / 2, len - 1}) {
                    const char saved = s.at(other);
                    s.at(other) = '<';
                    for (size_t pos = 0; pos <= len; ++pos) {
                        mismatches += static_cast<size_t>(sanitize::detail::find_first_html_special_simd(s, pos) !=
                                                          reference(s, pos));
                    }
                    s.at(other) = saved;
                }
                s.at(at) = 'a';
            }
        }
    }
    CHECK(mismatches == 0);
    // Bytes that only look close to a special are not one.
    CHECK(sanitize::detail::find_first_html_special_simd("%;=!#(\x7f\xa6\xbc", 0) == std::string_view::npos);
}
