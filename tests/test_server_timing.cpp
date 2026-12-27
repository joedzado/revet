#include <catch2/catch_test_macros.hpp>
#include <revet/htmx.hpp>
#include <revet/page.hpp>
#include <revet/web.hpp>
#include <thread>

TEST_CASE("web::server_timing_middleware emits coalesced spans and total", "[web][timing]") {
    const auto mw = web::server_timing_middleware();
    const web::Request req;
    const web::Response resp = mw(req, [] -> web::Response {
        {
            const web::TimingSpan s1("sql");
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        {
            const web::TimingSpan s2("sql");
            web::record_timing("render", 0.42);
        }
        return web::to_response(std::string("ok"));
    });

    const std::string_view hdr = resp.headers.get_view("Server-Timing");
    CHECK(hdr.contains("sql;dur="));
    CHECK(hdr.contains("render;dur=0.42"));
    CHECK(hdr.contains("total;dur="));
    // Repeated "sql" spans must be coalesced into a single entry.
    const auto first = hdr.find("sql;dur=");
    CHECK(hdr.find("sql;dur=", first + 1) == std::string_view::npos);
}

TEST_CASE("web::TimingSpan outside middleware is a safe no-op", "[web][timing]") {
    const web::TimingSpan s("orphan");
    web::record_timing("orphan2", 1.0);
    SUCCEED();
}

TEST_CASE("htmx::fast_config and standard_head defaultSettleDelay:0", "[htmx][page]") {
    const auto cfg = htmx::fast_config();
    CHECK(cfg.str == R"(<meta name="htmx-config" content="{&quot;defaultSettleDelay&quot;:0}">)");

    const auto head_default = html::standard_head({.title = "Fast"});
    CHECK(head_default.str.contains(R"(name="htmx-config")"));
    CHECK(head_default.str.contains("defaultSettleDelay"));

    const auto head_off = html::standard_head({.title = "Off", .fast_htmx = false});
    CHECK(!head_off.str.contains(R"(name="htmx-config")"));

    const auto head_custom = html::standard_head({.title = "Custom", .htmx_config = R"({"timeout":5000})"});
    CHECK(head_custom.str.contains("timeout"));
    CHECK(!head_custom.str.contains("defaultSettleDelay"));
}

TEST_CASE("htmx::attr::boost_target and trigger_mousedown", "[htmx]") {
    const html::id page_id{"page"};
    const auto b = htmx::attr::boost_target(page_id);
    CHECK(b.str == R"( hx-boost="true" hx-target="#page" hx-select="#page" hx-swap="outerHTML")");
    CHECK(htmx::attr::trigger_mousedown().str == R"( hx-trigger="mousedown")");
}

TEST_CASE("web::page_etag_middleware emits weak ETag and 304 on hit", "[web][etag]") {
    const auto mw = web::page_etag_middleware();
    web::Request req;
    req.method = web::Method::GET;

    const web::Response r1 = mw(req, [] -> web::Response { return web::to_response(html::p{"hello"}); });
    CHECK(r1.status.code == 200);
    const std::string etag(r1.headers.get_view("ETag"));
    CHECK(etag.starts_with("W/\""));
    CHECK(etag.size() == 20);
    CHECK(r1.headers.get_view("Cache-Control") == "private, no-cache");

    req.headers.data["if-none-match"] = etag;
    const web::Response r2 = mw(req, [] -> web::Response { return web::to_response(html::p{"hello"}); });
    CHECK(r2.status.code == 304);
    CHECK(r2.body.empty());
    CHECK(r2.headers.get_view("ETag") == etag);

    // Responses with hx-* headers are skipped.
    const web::Response r3 = mw(req, [] -> web::Response {
        web::Response r = web::to_response(html::p{"hello"});
        r.headers["HX-Trigger"] = "saved";
        return r;
    });
    CHECK(r3.status.code == 200);
    CHECK(r3.headers.get_view("ETag").empty());
}

TEST_CASE("html::Node floating_point uses shortest round-trip representation", "[html]") {
    CHECK(html::Node(12.5).str == "12.5");
    CHECK(html::Node(0.0).str == "0");
    CHECK(html::Node(-3.25).str == "-3.25");
}
