#include <catch2/catch_test_macros.hpp>
#include <filesystem>
#include <fstream>
#include <revet/css.hpp>
#include <revet/form.hpp>
#include <revet/html.hpp>
#include <revet/htmx.hpp>
#include <revet/page.hpp>
#include <revet/security.hpp>
#include <revet/ui.hpp>
#include <revet/web.hpp>
#include <string>

TEST_CASE("htmx script tags are deferred and support CSP nonces", "[modern-web]") {
    CHECK(htmx::script_tag().str == R"(<script src="/_revet/htmx.js" defer></script>)");
    CHECK(htmx::optimistic_script_tag().str == R"(<script src="/_revet/optimistic.js" defer></script>)");
    CHECK(htmx::script_tag("abc123").str == R"(<script src="/_revet/htmx.js" defer nonce="abc123"></script>)");
    CHECK(htmx::attr::swap_transition().str == R"( hx-swap="innerHTML transition:true")");
    CHECK(htmx::attr::swap_transition("outerHTML").str == R"( hx-swap="outerHTML transition:true")");
}

TEST_CASE("standard_head defaults to zero inline JS and emits color-scheme", "[modern-web]") {
    const auto head = html::standard_head({.title = "Test"});
    CHECK(head.str.contains(R"(<meta name="color-scheme" content="light dark">)"));
    CHECK(head.str.contains(R"(<script src="/_revet/htmx.js" defer></script>)"));
    CHECK(!head.str.contains("localStorage"));
}

TEST_CASE("Baseline HTML attributes, elements, and CSS helpers", "[modern-web]") {
    const auto btn = html::button{html::attr.type("button"), html::attr.commandfor("m1"), html::attr.command("show-modal"), "Open"};
    CHECK(btn.str == R"(<button type="button" commandfor="m1" command="show-modal">Open</button>)");

    const auto img = html::img{html::attr.src("/hero.avif"), html::attr.fetchpriority("high"), html::attr.decoding("async")};
    CHECK(img.str == R"(<img src="/hero.avif" fetchpriority="high" decoding="async">)");

    const auto prog = html::progress{html::attr.value("50"), html::attr.max("100")};
    CHECK(prog.str == R"(<progress value="50" max="100"></progress>)");

    const auto cls = html::css_class{html::css_props{.aspect_ratio = "16/9", .content_visibility = "auto", .text_wrap = "balance"}}
                         .focus_visible({.outline = "2px solid currentColor", .outline_offset = "2px"});
    CHECK(cls.rules.contains("aspect-ratio:16/9;"));
    CHECK(cls.rules.contains("content-visibility:auto;"));
    CHECK(cls.rules.contains("text-wrap:balance;"));
    REQUIRE(cls.pseudo.size() == 1);
    CHECK(cls.pseudo.at(0).first == ":focus-visible");
}

TEST_CASE("ui components eliminate JS and checkbox hacks", "[modern-web]") {
    const auto modal = ui::modal("m1", html::span{"Open"}, html::p{"Hi"});
    CHECK(modal.str.contains("<dialog"));
    CHECK(modal.str.contains(R"(closedby="any")"));
    CHECK(modal.str.contains(R"(commandfor="m1")"));
    CHECK(modal.str.contains(R"(command="show-modal")"));
    CHECK(modal.str.contains(R"(command="close")"));

    const auto tgl = ui::toggle("t1", "More", html::p{"Body"});
    CHECK(tgl.str.contains("<details"));
    CHECK(tgl.str.contains("<summary"));
    CHECK(!tgl.str.contains("type=\"checkbox\""));

    const auto dd = ui::dropdown(html::span{"Menu"}, ui::dropdown_item("Edit"));
    CHECK(dd.str.contains(R"(popover="auto")"));
    CHECK(dd.str.contains("popovertarget="));
    CHECK(dd.str.contains("<button"));
    CHECK(!dd.str.contains("type=\"checkbox\""));

    const auto copy = ui::clipboard::btn("hello");
    CHECK(copy.str.contains(R"(data-copy-text="hello")"));
    CHECK(!copy.str.contains("onclick="));
}

TEST_CASE("form::Field uses CSS classes and ARIA error linkage", "[modern-web]") {
    revet::Field<revet::Email> f;
    f.name = "email";
    f.value = "bad";
    f.error = "Invalid email";
    const auto node = html::Node(f);
    CHECK(!node.str.contains("style="));
    CHECK(node.str.contains(R"(aria-invalid="true")"));
    CHECK(node.str.contains(R"(aria-describedby="email-error")"));
    CHECK(node.str.contains(R"(id="email-error")"));
    CHECK(node.str.contains(R"(role="alert")"));
}

TEST_CASE("web::security middleware sets default headers and optional nonce CSP", "[modern-web]") {
    web::Request req;
    const auto mw = web::security::middleware({.strict_csp = true, .hsts_max_age = 31536000});
    std::string seen_nonce;
    const auto resp = mw(req, [&]() -> web::Response {
        seen_nonce = std::string(web::security::current_nonce());
        return web::to_response(std::string("ok"));
    });
    REQUIRE(!seen_nonce.empty());
    CHECK(web::security::current_nonce().empty());
    CHECK(resp.headers.get("X-Content-Type-Options") == "nosniff");
    CHECK(resp.headers.get("X-Frame-Options") == "DENY");
    CHECK(resp.headers.get("Referrer-Policy") == "strict-origin-when-cross-origin");
    CHECK(resp.headers.get("Cross-Origin-Opener-Policy") == "same-origin-allow-popups");
    CHECK(resp.headers.get("Cross-Origin-Resource-Policy") == "same-origin");
    CHECK(resp.headers.get("Content-Security-Policy").contains("'nonce-" + seen_nonce + "'"));
    CHECK(resp.headers.get("Strict-Transport-Security") == "max-age=31536000; includeSubDomains");
}

TEST_CASE("HTTP delivery: MIME types, ETag/304, and gzip compression", "[modern-web]") {
    CHECK(web::detail::mime_for("a.webp") == "image/webp");
    CHECK(web::detail::mime_for("a.avif") == "image/avif");
    CHECK(web::detail::mime_for("a.css") == "text/css; charset=utf-8");

    const auto base = std::filesystem::temp_directory_path() / "revet-modern-web-test";
    std::filesystem::remove_all(base);
    std::filesystem::create_directories(base);
    std::ofstream(base / "hello.txt") << "hello world";
    web::set_public_root(base);

    const auto r1 = web::serve_file("hello.txt");
    REQUIRE(r1.status.code == 200);
    const std::string etag = r1.headers.get("ETag");
    REQUIRE(!etag.empty());
    CHECK(r1.headers.get("Cache-Control") == "public, max-age=3600");

    web::Request req;
    req.headers["if-none-match"] = etag;
    const auto r2 = web::serve_file(req, "hello.txt");
    CHECK(r2.status.code == 304);
    CHECK(r2.body.empty());

    web::set_public_root({});
    std::filesystem::remove_all(base);

    web::Request gz_req;
    gz_req.headers["accept-encoding"] = "gzip, deflate, br";
    web::Response big = web::to_response(std::string(4096, 'A'));
    web::detail::maybe_compress(gz_req, big);
    CHECK(big.headers.get("Content-Encoding") == "gzip");
    CHECK(big.headers.get("Vary") == "Accept-Encoding");
    CHECK(big.body.size() < 200);
}
