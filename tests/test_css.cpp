#include <catch2/catch_test_macros.hpp>
#include <revet/css.hpp>
#include <revet/html.hpp>
#include <revet/ui.hpp>

// ── css_props ─────────────────────────────────────────────────────────────────

TEST_CASE("css_props — empty produces empty string", "[css]") {
    const html::css_props p{};
    CHECK(p.to_string().empty());
}

TEST_CASE("css_props — single property", "[css]") {
    const html::css_props p{.color = "red"};
    CHECK(p.to_string() == "color:red;");
}

TEST_CASE("css_props — multiple properties", "[css]") {
    const html::css_props p{.display = "flex", .gap = "1rem"};
    CHECK(p.to_string() == "display:flex;gap:1rem;");
}

TEST_CASE("css_props — complex properties", "[css]") {
    const html::css_props p{.margin = "0 auto", .padding = "1rem"};
    CHECK(p.to_string() == "margin:0 auto;padding:1rem;");
}

TEST_CASE("css_props — font properties", "[css]") {
    const html::css_props p{.color = "#333", .font_size = "1rem", .font_weight = "bold"};
    CHECK(p.to_string() == "color:#333;font-size:1rem;font-weight:bold;");
}

TEST_CASE("css_props — overwrite property", "[css]") {
    html::css_props p{.color = "red"};
    p.color = "blue";
    CHECK(p.to_string() == "color:blue;");
}

// ── css_class ─────────────────────────────────────────────────────────────────

TEST_CASE("css_class — from raw string", "[css]") {
    const html::css_class c{"color:red;"};
    CHECK(!c.name.empty());
    CHECK(c.name.starts_with("cw-"));
}

TEST_CASE("css_class — from css_props", "[css]") {
    const html::css_class c{html::css_props{.color = "blue"}};
    CHECK(!c.name.empty());
}

TEST_CASE("css_class — deduplication", "[css]") {
    const html::css_class c1{"color:red;"};
    const html::css_class c2{"color:red;"};
    CHECK(c1.name == c2.name);
}

TEST_CASE("css_class — uniqueness", "[css]") {
    const html::css_class c1{"color:red;"};
    const html::css_class c2{"color:blue;"};
    CHECK(c1.name != c2.name);
}

TEST_CASE("css_class — builder pattern", "[css]") {
    const html::css_class c{"color:red;"};
    const auto ch = c.hover(html::css_props{.color = "blue"});
    CHECK(ch.name != c.name);
    CHECK(ch.pseudo.size() == 1);
}

TEST_CASE("css_class — the pseudo rules are part of the name", "[css]") {
    const html::css_class base{"color:red;"};
    CHECK(base.hover(html::css_props{.color = "blue"}).name == base.hover(html::css_props{.color = "blue"}).name);
    CHECK(base.hover(html::css_props{.color = "blue"}).name != base.hover(html::css_props{.color = "green"}).name);
    // extra() after hover() must keep the hover rule in the name.
    CHECK(base.hover(html::css_props{.color = "blue"}).extra("a:b;").name !=
          base.hover(html::css_props{.color = "green"}).extra("a:b;").name);
}

// ── html_doc styling ──────────────────────────────────────────────────────────

TEST_CASE("html_doc — injects styles", "[css]") {
    const html::css_class c{"color:red;"};
    const std::string out = html::html_doc{html::body{html::div{c, "hello"}}};

    CHECK(out.contains("<style>"));
    CHECK(out.contains(".cw-"));
    CHECK(out.contains("color:red;"));
}

TEST_CASE("html_doc — multiple classes", "[css]") {
    const html::css_class c1{"color:red;"};
    const html::css_class c2{"font-weight:bold;"};
    const std::string out = html::html_doc{html::body{html::div{c1, c2, "hello"}}};

    CHECK(out.contains("color:red;"));
    CHECK(out.contains("font-weight:bold;"));
}

TEST_CASE("html_doc — pseudo selectors", "[css]") {
    const html::css_class c = html::css_class{"color:red;"}.hover(html::css_props{.color = "blue"});
    const std::string out = html::html_doc{html::body{html::div{c, "hello"}}};

    CHECK(out.contains(":hover"));
    CHECK(out.contains("color:blue;"));
}

TEST_CASE("css_props emits flex-flow and html_doc escapes csp_nonce", "[css]") {
    const html::css_props p{.flex_flow = "row wrap"};
    CHECK(p.to_string().contains("flex-flow:row wrap;"));

    html::detail::csp_nonce() = R"(abc" onload="evil)";
    html::detail::ui_js_registry().emplace("nonce_test", "console.log(1);");
    const std::string out = html::html_doc{html::body{html::p{"hi"}}};
    html::detail::csp_nonce().clear();
    CHECK(out.contains("nonce=\"abc&quot; onload=&quot;evil\""));
}

TEST_CASE("attr_value move constructor rebinds view to moved owned storage", "[css]") {
    std::optional<html::attr_value> moved;
    {
        html::attr_value src(123456);
        moved.emplace(std::move(src));
        src.owned = "OVERWRITTEN";
    }
    CHECK(moved->s == "123456");
}

TEST_CASE("html_doc keeps doctype first without head and ui::sidebar sanitizes id", "[css]") {
    const html::css_class c{"color:green;"};
    const std::string no_head = html::html_doc{html::body{html::div{c, "x"}}};
    CHECK(no_head.starts_with("<!DOCTYPE html><html><style>"));
    CHECK(no_head.contains("color:green;"));

    const std::string sb = ui::sidebar("nav bar\" onclick=x", html::div{"s"}, html::div{"m"});
    CHECK(sb.contains("id=\"uisb-navbaronclickx\""));
    CHECK(sb.contains("for=\"uisb-navbaronclickx\""));

    (void)ui::clipboard::text("secret");
    const std::string clip_doc = html::html_doc{html::body{html::p{"x"}}};
    CHECK(clip_doc.contains("el.innerHTML"));
}
