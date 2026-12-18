// Regression: under strict CSP, inline event handlers and un-nonced <script> tags are blocked,
// so behaviour built on them silently stops working (the API keys Revoke button lost its confirm).
#include <catch2/catch_test_macros.hpp>
#include <revet/css.hpp>
#include <revet/html.hpp>
#include <revet/ui.hpp>
#include <string>

namespace {
struct NonceScope {
    explicit NonceScope(std::string n) {
        html::detail::csp_nonce() = std::move(n);
    }
    NonceScope(const NonceScope&) = delete;
    auto operator=(const NonceScope&) -> NonceScope& = delete;
    NonceScope(NonceScope&&) = delete;
    auto operator=(NonceScope&&) -> NonceScope& = delete;
    ~NonceScope() {
        html::detail::csp_nonce().clear();
    }
};
} // namespace

TEST_CASE("strict CSP: ui:: scripts carry the request nonce", "[csp][ui]") {
    const NonceScope scope("abc123");
    const std::string out = html::html_doc{html::body{html::form{ui::js::confirm("Sure?"), "x"}}};
    CHECK(out.find("<script nonce=\"abc123\">") != std::string::npos);
    CHECK(out.find("<script>") == std::string::npos);
}

TEST_CASE("strict CSP off: ui:: scripts have no nonce attribute", "[csp][ui]") {
    const std::string out = html::html_doc{html::body{html::form{ui::js::confirm("Sure?"), "x"}}};
    CHECK(out.find("<script>") != std::string::npos);
    CHECK(out.find("nonce=") == std::string::npos);
}

TEST_CASE("ui::js::confirm and select_on_focus use data attributes, not inline handlers", "[csp][ui]") {
    const std::string out =
        html::html_doc{html::body{html::form{ui::js::confirm("Revoke?"), html::input{ui::js::select_on_focus()}}}};
    CHECK(out.find("data-confirm=\"Revoke?\"") != std::string::npos);
    CHECK(out.find("data-select-on-focus") != std::string::npos);
    CHECK(out.find("onclick") == std::string::npos);
}
