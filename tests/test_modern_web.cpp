#include <array>
#include <catch2/catch_test_macros.hpp>
#include <filesystem>
#include <fstream>
#include <revet/c_api.hpp>
#include <revet/css.hpp>
#include <revet/form.hpp>
#include <revet/html.hpp>
#include <revet/htmx.hpp>
#include <revet/page.hpp>
#include <revet/security.hpp>
#include <revet/ui.hpp>
#include <revet/web.hpp>
#include <string>
#include <sys/socket.h>
#include <unistd.h>
#include <zlib.h>

TEST_CASE("htmx script tags are deferred and support CSP nonces", "[modern-web]") {
    CHECK(htmx::script_tag().str ==
          R"(<meta name="htmx-config" content="{&quot;defaultSettleDelay&quot;:0}"><script src="/_revet/htmx.js" defer></script>)");
    CHECK(htmx::script_tag("", false).str == R"(<script src="/_revet/htmx.js" defer></script>)");
    CHECK(htmx::optimistic_script_tag().str == R"(<script src="/_revet/optimistic.js" defer></script>)");
    CHECK(htmx::script_tag("abc123").str ==
          R"(<meta name="htmx-config" content="{&quot;defaultSettleDelay&quot;:0}"><script src="/_revet/htmx.js" defer nonce="abc123"></script>)");
    CHECK(htmx::script_tag("abc123", false).str == R"(<script src="/_revet/htmx.js" defer nonce="abc123"></script>)");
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
    const auto btn =
        html::button{html::attr.type("button"), html::attr.commandfor("m1"), html::attr.command("show-modal"), "Open"};
    CHECK(btn.str == R"(<button type="button" commandfor="m1" command="show-modal">Open</button>)");

    const auto img =
        html::img{html::attr.src("/hero.avif"), html::attr.fetchpriority("high"), html::attr.decoding("async")};
    CHECK(img.str == R"(<img src="/hero.avif" fetchpriority="high" decoding="async">)");

    const auto prog = html::progress{html::attr.value("50"), html::attr.max("100")};
    CHECK(prog.str == R"(<progress value="50" max="100"></progress>)");

    const auto cls =
        html::css_class{html::css_props{.aspect_ratio = "16/9", .content_visibility = "auto", .text_wrap = "balance"}}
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

    // Special char in field name must not be double-escaped in err_id.
    f.name = "a&b";
    const auto escaped_node = html::Node(f);
    CHECK(escaped_node.str.contains(R"(id="a&amp;b-error")"));
    CHECK_FALSE(escaped_node.str.contains("&amp;amp;"));
}

TEST_CASE("speculation_rules_prefetch JSON-escapes eagerness and falls back to csp_nonce", "[modern-web]") {
    html::detail::csp_nonce() = "test-nonce-123";
    const auto sr = html::speculation_rules_prefetch(R"(moderate"})");
    const auto head = html::standard_head({.title = "T", .theme_restore = true, .htmx = false});
    html::detail::csp_nonce().clear();
    CHECK(sr.str.contains(R"(nonce="test-nonce-123")"));
    CHECK_FALSE(sr.str.contains("&quot;"));
    CHECK(sr.str.contains(R"("eagerness":"moderate")"));
    CHECK(head.str.contains(R"(<script nonce="test-nonce-123">)"));
}

TEST_CASE("web::security middleware sets default headers and optional nonce CSP", "[modern-web]") {
    const web::Request req;
    const auto mw = web::security::middleware({.strict_csp = true, .hsts_max_age = 31536000});
    std::string seen_nonce;
    const auto resp = mw(req, [&] -> web::Response {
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

    // Small responses, non-compressible MIME types, and clients without gzip are left untouched.
    web::Response small_resp = web::to_response(std::string(64, 'A'));
    web::detail::maybe_compress(gz_req, small_resp);
    CHECK(small_resp.headers.get("Content-Encoding").empty());

    web::Response png_resp{.body = std::string(4096, 'A'), .content_type = "image/png"};
    web::detail::maybe_compress(gz_req, png_resp);
    CHECK(png_resp.headers.get("Content-Encoding").empty());

    const web::Request plain_req;
    web::Response plain_big = web::to_response(std::string(4096, 'A'));
    web::detail::maybe_compress(plain_req, plain_big);
    CHECK(plain_big.headers.get("Content-Encoding").empty());
}

TEST_CASE("speculation rules, exclusive accordion, and ui ARIA", "[modern-web]") {
    const auto spec = html::speculation_rules_prefetch("moderate", "n1");
    CHECK(spec.str.contains(R"(type="speculationrules")"));
    CHECK(spec.str.contains(R"(nonce="n1")"));
    CHECK(spec.str.contains("/logout"));
    CHECK(spec.str.contains("/api/*"));

    const auto acc =
        ui::accordion({{.title = "One", .body = html::p{"A"}}, {.title = "Two", .body = html::p{"B"}}}, "faq");
    CHECK(acc.str.contains(R"(<details name="faq">)"));

    const auto tabs = ui::tabs("t", {{.id = "a", .label = "A", .content = html::p{"1"}}});
    CHECK(tabs.str.contains(R"(role="tablist")"));
    CHECK(tabs.str.contains(R"(role="tabpanel")"));

    const auto tip = ui::tooltip(html::span{"?"}, "Help");
    CHECK(tip.str.contains(R"(role="tooltip")"));

    const auto tm = ui::theme_toggle("demo");
    CHECK(tm.str.contains(R"(aria-label="Toggle dark mode")"));
    CHECK(tm.str.contains(R"(aria-hidden="true")"));
}

TEST_CASE("security middleware default mode preserves handler headers", "[modern-web]") {
    const web::Request req;
    const auto mw = web::security::middleware();
    const auto resp = mw(req, [] -> web::Response {
        auto r = web::to_response(std::string("ok"));
        r.headers["Referrer-Policy"] = "no-referrer";
        return r;
    });
    CHECK(resp.headers.get("Referrer-Policy") == "no-referrer");
    CHECK(resp.headers.get("Content-Security-Policy") == "frame-ancestors 'none'");
    CHECK(resp.headers.get("Strict-Transport-Security").empty());
}

TEST_CASE("HEAD send_response emits Content-Length with empty wire body", "[modern-web]") {
    std::array<int, 2> fds{-1, -1};
    REQUIRE(socketpair(AF_UNIX, SOCK_STREAM, 0, fds.data()) == 0);
    const web::Response resp = web::to_response(std::string("hello world"));
    web::send_response(fds.at(0), resp, /*head_only=*/true);
    close(fds.at(0));

    std::string wire;
    std::array<char, 512> buf{};
    for (ssize_t n = 0; (n = read(fds.at(1), buf.data(), buf.size())) > 0;) {
        wire.append(buf.data(), static_cast<std::size_t>(n));
    }
    close(fds.at(1));

    CHECK(wire.contains("Content-Length: 11\r\n"));
    CHECK(wire.ends_with("\r\n\r\n"));
    CHECK(!wire.contains("hello world"));
}

namespace {
auto run_raw_http(const std::vector<web::Route>& routes, std::string_view raw_req) -> std::string {
    std::array<int, 2> fds{-1, -1};
    REQUIRE(socketpair(AF_UNIX, SOCK_STREAM, 0, fds.data()) == 0);
    const ssize_t wrote = write(fds.at(1), raw_req.data(), raw_req.size());
    REQUIRE(wrote == static_cast<ssize_t>(raw_req.size()));
    shutdown(fds.at(1), SHUT_WR);

    web::on_client(fds.at(0), routes);

    std::string wire;
    std::array<char, 1024> buf{};
    for (ssize_t n = 0; (n = read(fds.at(1), buf.data(), buf.size())) > 0;) {
        wire.append(buf.data(), static_cast<std::size_t>(n));
    }
    close(fds.at(1));
    return wire;
}

auto gunzip(std::string_view compressed) -> std::string {
    z_stream zs{};
    REQUIRE(inflateInit2(&zs, 15 + 16) == Z_OK);
    zs.next_in = web::c_api::zlib_input(compressed);
    zs.avail_in = static_cast<uInt>(compressed.size());
    std::string out;
    std::array<char, 1024> buf{};
    int rc = Z_OK;
    while (rc == Z_OK) {
        zs.next_out = web::c_api::uchars(buf);
        zs.avail_out = static_cast<uInt>(buf.size());
        rc = inflate(&zs, Z_NO_FLUSH);
        out.append(buf.data(), buf.size() - zs.avail_out);
    }
    inflateEnd(&zs);
    REQUIRE(rc == Z_STREAM_END);
    return out;
}
} // namespace

TEST_CASE("on_client end-to-end: gzip round-trip, HEAD routing, and unique CSP nonces", "[modern-web]") {
    const std::string payload(3000, 'Z');
    web::Route r;
    r.path = "/big";
    r.guards.push_back(web::security::middleware({.strict_csp = true}));
    r.get = [&](const web::Request&) -> web::Response { return web::to_response(payload); };
    const std::vector<web::Route> routes{r};

    // 1. GET with Accept-Encoding: gzip -> valid gzip stream that decompresses to exact payload.
    const std::string get_wire =
        run_raw_http(routes, "GET /big HTTP/1.1\r\nHost: localhost\r\nAccept-Encoding: gzip\r\n\r\n");
    const auto split = get_wire.find("\r\n\r\n");
    REQUIRE(split != std::string::npos);
    const std::string headers = get_wire.substr(0, split);
    const std::string body = get_wire.substr(split + 4);
    CHECK(headers.contains("HTTP/1.1 200 OK"));
    CHECK(headers.contains("Content-Encoding: gzip"));
    CHECK(headers.contains("Vary: Accept-Encoding"));
    CHECK(headers.contains("X-Content-Type-Options: nosniff"));
    CHECK(gunzip(body) == payload);

    // 2. Second request generates a fresh, distinct CSP nonce.
    const std::string get_wire2 = run_raw_http(routes, "GET /big HTTP/1.1\r\nHost: localhost\r\n\r\n");
    const auto n1_pos = headers.find("'nonce-");
    const auto n2_pos = get_wire2.find("'nonce-");
    REQUIRE(n1_pos != std::string::npos);
    REQUIRE(n2_pos != std::string::npos);
    CHECK(headers.substr(n1_pos, 32) != get_wire2.substr(n2_pos, 32));

    // 3. HEAD hits the GET handler and returns headers + Content-Length with empty body.
    const std::string head_wire = run_raw_http(routes, "HEAD /big HTTP/1.1\r\nHost: localhost\r\n\r\n");
    CHECK(head_wire.contains("HTTP/1.1 200 OK"));
    CHECK(head_wire.contains("Content-Length: 3000\r\n"));
    CHECK(head_wire.ends_with("\r\n\r\n"));
}
