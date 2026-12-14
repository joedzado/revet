#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <optional>
#include <print>
#include <revet/c_api.hpp>
#include <revet/cbor.hpp>
#include <revet/crypto.hpp>
#include <revet/csrf.hpp>
#include <revet/css.hpp>
#include <revet/db/pg_params.hpp>
#include <revet/db/sqlite.hpp>
#include <revet/decimal.hpp>
#include <revet/hash.hpp>
#include <revet/html.hpp>
#include <revet/json.hpp>
#include <revet/json_write.hpp>
#include <revet/otp.hpp>
#include <revet/page.hpp>
#include <revet/rate_limit.hpp>
#include <revet/sanitize.hpp>
#include <revet/svg.hpp>
#include <revet/time.hpp>
#include <revet/ui.hpp>
#include <revet/validate.hpp>
#include <revet/web.hpp>
#include <revet/websocket.hpp>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;

template<typename T>
inline void do_not_optimize(const T& val) {
    asm volatile("" : : "r,m"(val) : "memory");
}

struct Stats {
    std::string name;
    double mean_ns = 0.0;
    double median_ns = 0.0;
    double stddev_ns = 0.0;
    double low_ns = 0.0;
    double high_ns = 0.0;
    std::size_t samples = 0;
    std::size_t iters_per_sample = 0;
};

struct BenchCase {
    std::string name;
    std::function<void()> fn;
};

auto measure_case(const BenchCase& bc, std::size_t num_samples) -> Stats {
    // Warmup and auto-calibrate iterations so each sample takes ~1.5 ms.
    std::size_t iters = 1;
    while (true) {
        const auto t0 = Clock::now();
        for (std::size_t i = 0; i < iters; ++i) {
            bc.fn();
        }
        const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - t0).count();
        if (ns >= 1'500'000 || iters >= 1'000'000) {
            if (ns > 0 && ns < 1'500'000) {
                const auto scale = static_cast<std::size_t>(std::ceil(1'500'000.0 / static_cast<double>(ns)));
                iters = std::min<std::size_t>(iters * std::max<std::size_t>(scale, 1), 2'000'000);
            }
            break;
        }
        iters *= (ns < 100'000 ? 8 : 2);
    }

    std::vector<double> per_iter_ns;
    per_iter_ns.reserve(num_samples);
    for (std::size_t s = 0; s < num_samples; ++s) {
        const auto t0 = Clock::now();
        for (std::size_t i = 0; i < iters; ++i) {
            bc.fn();
        }
        const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - t0).count();
        per_iter_ns.push_back(static_cast<double>(ns) / static_cast<double>(iters));
    }

    double sum = 0.0;
    for (const double v : per_iter_ns) {
        sum += v;
    }
    const double mean = sum / static_cast<double>(per_iter_ns.size());
    double sq_diff = 0.0;
    for (const double v : per_iter_ns) {
        const double d = v - mean;
        sq_diff += d * d;
    }
    const double stddev =
        per_iter_ns.size() > 1 ? std::sqrt(sq_diff / static_cast<double>(per_iter_ns.size() - 1)) : 0.0;
    const double half_ci = 1.96 * stddev / std::sqrt(static_cast<double>(per_iter_ns.size()));

    std::ranges::sort(per_iter_ns);
    const std::size_t mid = per_iter_ns.size() / 2;
    const double median =
        (per_iter_ns.size() % 2 == 1) ? per_iter_ns[mid] : 0.5 * (per_iter_ns[mid - 1] + per_iter_ns[mid]);

    return Stats{
        .name = bc.name,
        .mean_ns = mean,
        .median_ns = median,
        .stddev_ns = stddev,
        .low_ns = std::max(0.0, mean - half_ci),
        .high_ns = mean + half_ci,
        .samples = num_samples,
        .iters_per_sample = iters,
    };
}

auto make_repeated(std::string_view unit, std::size_t target_bytes) -> std::string {
    std::string out;
    out.reserve(target_bytes + unit.size());
    while (out.size() < target_bytes) {
        out.append(unit);
    }
    out.resize(target_bytes);
    return out;
}

auto make_masked_ws_frame(web::ws::Opcode op, std::string_view payload,
                          std::array<std::uint8_t, 4> mask = {0x37, 0xFA, 0x21, 0x3D}) -> std::string {
    std::string out;
    out.reserve(payload.size() + 14);
    out.push_back(static_cast<char>(0x80U | static_cast<std::uint8_t>(op)));
    const std::size_t n = payload.size();
    if (n < 126) {
        out.push_back(static_cast<char>(0x80U | n));
    } else if (n <= 0xFFFF) {
        out.push_back(static_cast<char>(0x80U | 126U));
        out.push_back(static_cast<char>((n >> 8U) & 0xFFU));
        out.push_back(static_cast<char>(n & 0xFFU));
    } else {
        out.push_back(static_cast<char>(0x80U | 127U));
        for (int i = 7; i >= 0; --i) {
            out.push_back(
                static_cast<char>((static_cast<std::uint64_t>(n) >> (static_cast<unsigned>(i) * 8U)) & 0xFFU));
        }
    }
    for (const auto m : mask) {
        out.push_back(static_cast<char>(m));
    }
    for (std::size_t i = 0; i < n; ++i) {
        out.push_back(static_cast<char>(static_cast<std::uint8_t>(payload[i]) ^ mask[i & 3U]));
    }
    return out;
}

auto hex_to_bytes(std::string_view h) -> std::string {
    std::string out;
    out.reserve(h.size() / 2);
    for (std::size_t i = 0; i + 1 < h.size(); i += 2) {
        unsigned val = 0;
        const auto [ptr, ec] = std::from_chars(h.data() + i, h.data() + i + 2, val, 16);
        if (ec == std::errc{} && ptr == h.data() + i + 2) {
            out.push_back(static_cast<char>(val));
        }
    }
    return out;
}

struct Fixtures {
    std::string clean_64 = "The quick brown fox jumps over the lazy dog 0123456789 abcdefghi";
    std::string clean_1k = make_repeated(clean_64, 1024);
    std::string clean_4k = make_repeated(clean_64, 4096);
    std::string clean_64k = make_repeated(clean_64, 65536);

    std::string html_4k = make_repeated("<div class=\"card\">Tom & Jerry's <b>\"big\"</b> adventure</div>\n", 4096);
    std::string json_str_4k =
        make_repeated("line 1\t\"quoted\" \\path\\to\\file <tag>\nnormal ascii text payload 0123456789 ", 4096);
    std::string json_doc_4k;

    std::string utf8_4k = make_repeated("Hello 世界! Café naïve résumé — 🚀✨ 0123456789 plain ascii padding ", 4096);
    std::string utf8_64k = make_repeated(utf8_4k, 65536);

    std::string b64_4k = sanitize::base64_encode(clean_4k);
    std::string b64_64k = sanitize::base64_encode(clean_64k);

    std::string url_clean_1k = make_repeated("alpha_beta-gamma.delta~0123456789", 1024);
    std::string url_raw_1k = make_repeated("hello world! foo=bar&baz=qux/path?x=100% ", 1024);
    std::string url_enc_1k = sanitize::url_encode(url_raw_1k);

    std::string ws_bin_64k = make_masked_ws_frame(web::ws::Opcode::Binary, clean_64k);
    std::string ws_txt_64k = make_masked_ws_frame(web::ws::Opcode::Text, utf8_64k);

    std::string header_key = "X-Forwarded-Proto-Custom-Header-Name";
    std::string form_body = "name=Alice+Smith&email=alice%40example.com&age=30&city=New+York&country=US&agree=on";
    std::string raw_http_req = "GET /users/42/posts?page=2&sort=created_at&tag=c%2B%2B&filter=active HTTP/1.1\r\n"
                               "Host: example.dzado.net\r\n"
                               "User-Agent: Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) AppleWebKit/537.36\r\n"
                               "Accept: text/html,application/xhtml+xml,application/xml;q=0.9,*/*;q=0.8\r\n"
                               "Accept-Encoding: gzip, deflate, br\r\n"
                               "Accept-Language: en-US,en;q=0.9\r\n"
                               "Connection: keep-alive\r\n"
                               "Cache-Control: no-cache\r\n"
                               "HX-Request: true\r\n"
                               "HX-Current-URL: https://example.dzado.net/users/42\r\n"
                               "Cookie: session=abc123def456; theme=dark; _csrf=deadbeef0123456789\r\n"
                               "\r\n";
    std::string multipart_boundary = "----RevetBoundary7MA4YWxkTrZu0gW";
    std::string multipart_body;
    std::vector<std::string> route_patterns = {
        "/",
        "/login",
        "/logout",
        "/signup",
        "/settings",
        "/settings/profile",
        "/settings/security",
        "/settings/passkeys",
        "/dashboard",
        "/dashboard/metrics",
        "/projects",
        "/projects/new",
        "/projects/:id",
        "/projects/:id/edit",
        "/projects/:id/members",
        "/projects/:id/tasks",
        "/projects/:id/tasks/:tid",
        "/users",
        "/users/:uid",
        "/users/:uid/profile",
        "/users/:uid/posts",
        "/users/:uid/posts/:pid",
        "/users/:uid/posts/:pid/comments",
        "/api/v1/health",
        "/api/v1/users",
        "/api/v1/users/:uid",
        "/api/v1/projects/:id",
        "/api/v1/projects/:id/items/:iid",
        "/api/v1/search",
        "/users/:uid/posts/:pid/comments/:cid/replies/:rid",
    };
    std::vector<web::Route> routes;
    std::optional<web::detail::RouteIndex> route_index;
    web::ParamMap headers;
    web::ParamMap valid_form;
    std::shared_ptr<web::rate_limit::Limiter> limiter;
    std::string csrf_token;
    std::string csrf_sealed;
    std::string otp_secret = "12345678901234567890";
    std::string otp_b32 = web::otp::base32_encode(otp_secret);

    // WebAuthn-like CBOR COSE key map: {1: 2, 3: -7, -1: 1, -2: h'32B', -3: h'32B'}
    std::string cbor_key = hex_to_bytes("a5010203262001215820"
                                        "0102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f20"
                                        "225820"
                                        "2122232425262728292a2b2c2d2e2f303132333435363738393a3b3c3d3e3f40");

    std::string encrypted_1k;
    std::string token_a = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
    std::string token_b = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcde0";

    web::c_api::UniqueFd ws_peer;
    std::shared_ptr<web::ws::Conn> ws_conn;
    std::string sqlite_path;
    std::unique_ptr<db::sqlite::Pool> sqlite_pool;
    web::Request static_req;
    std::string js_path;

    ~Fixtures() {
        if (!js_path.empty()) {
            std::error_code ec;
            std::filesystem::remove(js_path, ec);
        }
        sqlite_pool.reset();
        if (!sqlite_path.empty()) {
            std::error_code ec;
            std::filesystem::remove(sqlite_path, ec);
            std::filesystem::remove(sqlite_path + "-wal", ec);
            std::filesystem::remove(sqlite_path + "-shm", ec);
        }
    }

    Fixtures() {
        headers.data["host"] = "example.dzado.net";
        headers.data["user-agent"] = "Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7)";
        headers.data["accept"] = "text/html,application/xhtml+xml";
        headers.data["accept-encoding"] = "gzip, deflate, br";
        headers.data["accept-language"] = "en-US,en;q=0.9";
        headers.data["connection"] = "keep-alive";
        headers.data["cache-control"] = "no-cache";
        headers.data["content-type"] = "application/x-www-form-urlencoded";

        revet::json::Writer w;
        w.object().key("items").array();
        for (int i = 0; i < 40; ++i) {
            w.object()
                .field("id", i)
                .field("name", "item-name-value")
                .field("active", (i % 2) == 0)
                .field("score", 12.345 + static_cast<double>(i))
                .end();
        }
        w.end().end();
        json_doc_4k = std::move(w).str();

        ::setenv("REVET_COOKIE_KEY", "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef", 0);
        encrypted_1k = web::crypto::encrypt(clean_1k);
        csrf_token = web::csrf::generate_token();
        csrf_sealed = web::csrf::seal_cookie(csrf_token);

        valid_form.data["name"] = "Alice Smith";
        valid_form.data["email"] = "alice.smith@example.com";
        valid_form.data["username"] = "alice_42";
        valid_form.data["slug"] = "my-cool-project-2026";
        valid_form.data["bio"] = "Building fast web applications in C++23.";

        routes.reserve(route_patterns.size());
        for (const auto& pat : route_patterns) {
            web::Route r;
            r.path = pat;
            routes.push_back(std::move(r));
        }
        route_index.emplace(routes);

        static_req.headers.data["accept-encoding"] = "gzip, deflate, br";
        (void)web::serve_static_asset(static_req, html_4k, "text/html", "public, max-age=3600");

        {
            // About 48 KB of script-like text: words drawn from a small vocabulary, so it
            // compresses about as a real script does.
            constexpr std::array<std::string_view, 16> words = {
                "function", "return",  "const ", "element", "(event)", " => {",   "document.", "querySelector",
                "if (",     "} else ", "this.",  "length",  "=== ",    "null;\n", "value",     "addEventListener"};
            std::string js;
            std::uint32_t x = 12345;
            while (js.size() < 48 * 1024) {
                x = (x * 1664525U) + 1013904223U;
                js += words.at((x >> 13U) % words.size());
                js += static_cast<char>('a' + ((x >> 20U) % 26U));
            }
            js_path = std::format("/tmp/revet_perf_js_{}.js", ::getpid());
            std::ofstream(js_path, std::ios::binary) << js;
        }

        sqlite_path = std::format("/tmp/revet_perf_db_{}.db", ::getpid());
        sqlite_pool = std::make_unique<db::sqlite::Pool>(sqlite_path, 1);
        {
            db::sqlite::Handle<db::Write> h(*sqlite_pool);
            h.exec("CREATE TABLE items (id INTEGER PRIMARY KEY, name TEXT NOT NULL, score REAL, active INTEGER)");
            for (int i = 0; i < 50; ++i) {
                h.exec("INSERT INTO items (id, name, score, active) VALUES (?, ?, ?, ?)", i, "item-name-value",
                       12.345 + static_cast<double>(i), i % 2);
            }
        }

        limiter = web::rate_limit::Limiter::make({.burst = 1'000'000.0, .per_second = 1'000'000.0});
        const auto t0 = web::rate_limit::Clock::now();
        for (int i = 0; i < 64; ++i) {
            (void)limiter->take("10.0.0." + std::to_string(i), t0);
        }

        multipart_body = "--" + multipart_boundary + "\r\nContent-Disposition: form-data; name=\"title\"\r\n\r\n" +
                         make_repeated("Hello world multipart form field ", 512) + "\r\n--" + multipart_boundary +
                         "\r\nContent-Disposition: form-data; name=\"body\"\r\n\r\n" +
                         make_repeated("Body content line 0123456789\n", 2048) + "\r\n--" + multipart_boundary +
                         "\r\nContent-Disposition: form-data; name=\"tags\"\r\n\r\ncpp,simd,revet,web" + "\r\n--" +
                         multipart_boundary + "\r\nContent-Disposition: form-data; name=\"visibility\"\r\n\r\npublic" +
                         "\r\n--" + multipart_boundary + "--\r\n";

        std::array<int, 2> fds{-1, -1};
        if (::socketpair(AF_UNIX, SOCK_STREAM, 0, fds.data()) == 0) {
            ws_peer = web::c_api::UniqueFd(fds[1]);
            ws_conn = web::ws::Conn::make(fds[0], 0);
        }
    }
};

auto build_suite(Fixtures& fx) -> std::vector<BenchCase> {
    std::vector<BenchCase> cases;
    cases.push_back({"html_escape clean 64B", [&] { do_not_optimize(sanitize::html_escape(fx.clean_64)); }});
    cases.push_back({"html_escape clean 4KB", [&] { do_not_optimize(sanitize::html_escape(fx.clean_4k)); }});
    cases.push_back({"html_escape clean 64KB", [&] { do_not_optimize(sanitize::html_escape(fx.clean_64k)); }});
    cases.push_back({"html_escape dirty 4KB", [&] { do_not_optimize(sanitize::html_escape(fx.html_4k)); }});
    cases.push_back({"html_node_fragment 20", [&] {
                         auto n = html::fragment(html::attr.type("text"), html::attr.name("email"),
                                                 html::attr.placeholder("Enter email"), html::raw(" .input .w-full"),
                                                 html::Node{"Hello <World> & \"friends\""});
                         do_not_optimize(n.str);
                     }});
    cases.push_back({"html_dom_tree", [&] {
                         auto page = html::div(
                             " .card", " .shadow", html::h2(" .title", "User Dashboard"),
                             html::ul(" .list", html::li(" .item", "Alice"), html::li(" .item", "Bob"),
                                      html::li(" .item", "Charlie"), html::li(" .item", "Diana")),
                             html::p(" .muted", "Welcome back ", html::a(html::attr.href("/profile"), "View Profile")));
                         do_not_optimize(page.str);
                     }});
    cases.push_back({"css_props_to_string", [&] {
                         const html::css_props p{.display = "flex",
                                                 .width = "100%",
                                                 .padding = "12px 16px",
                                                 .flex_direction = "column",
                                                 .justify_content = "space-between",
                                                 .align_items = "center",
                                                 .gap = "8px",
                                                 .border_radius = "8px",
                                                 .background_color = "#111827",
                                                 .color = "#f9fafb"};
                         do_not_optimize(p.to_string());
                     }});

    cases.push_back({"json_quote clean 4KB", [&] { do_not_optimize(revet::json::quote(fx.clean_4k)); }});
    cases.push_back({"json_quote dirty 4KB", [&] { do_not_optimize(revet::json::quote(fx.json_str_4k)); }});
    cases.push_back({"json_quote clean 64KB", [&] { do_not_optimize(revet::json::quote(fx.clean_64k)); }});
    cases.push_back({"json_quote short 12B", [&] { do_not_optimize(revet::json::quote("item-name-12")); }});
    cases.push_back({"json_parse 4KB", [&] {
                         revet::json::Document doc(fx.json_doc_4k);
                         auto root = doc.root();
                         auto items = static_cast<std::vector<revet::json::Value>>(root.at("items"));
                         std::int64_t sum = 0;
                         for (auto& it : items) {
                             sum += it.get<std::int64_t>("id", 0);
                         }
                         do_not_optimize(sum);
                     }});

    cases.push_back({"ws_utf8_valid ascii 64KB", [&] { do_not_optimize(web::ws::detail::utf8_valid(fx.clean_64k)); }});
    cases.push_back(
        {"ws_utf8_valid multibyte 64KB", [&] { do_not_optimize(web::ws::detail::utf8_valid(fx.utf8_64k)); }});
    if (fx.ws_conn != nullptr) {
        cases.push_back({"ws_recv_unmask binary 64KB", [&] {
                             fx.ws_conn->prime(fx.ws_bin_64k);
                             do_not_optimize(fx.ws_conn->recv());
                         }});
        cases.push_back({"ws_recv_unmask+utf8 text 64KB", [&] {
                             fx.ws_conn->prime(fx.ws_txt_64k);
                             do_not_optimize(fx.ws_conn->recv());
                         }});
    }

    cases.push_back({"base64_encode 4KB", [&] { do_not_optimize(sanitize::base64_encode(fx.clean_4k)); }});
    cases.push_back({"base64_encode 64KB", [&] { do_not_optimize(sanitize::base64_encode(fx.clean_64k)); }});
    cases.push_back({"base64_decode 4KB", [&] { do_not_optimize(sanitize::base64_decode(fx.b64_4k)); }});
    cases.push_back({"base64_decode 64KB", [&] { do_not_optimize(sanitize::base64_decode(fx.b64_64k)); }});

    cases.push_back({"url_encode clean 1KB", [&] { do_not_optimize(sanitize::url_encode(fx.url_clean_1k)); }});
    cases.push_back({"url_encode dirty 1KB", [&] { do_not_optimize(sanitize::url_encode(fx.url_raw_1k)); }});
    cases.push_back({"url_decode dirty 1KB", [&] { do_not_optimize(sanitize::url_decode(fx.url_enc_1k)); }});

    cases.push_back({"http_has_header_ci miss",
                     [&] { do_not_optimize(web::detail::has_header_ci(fx.headers, "Content-Encoding")); }});
    cases.push_back(
        {"http_is_header_tchar 36B", [&] { do_not_optimize(web::detail::is_header_tchar_all(fx.header_key)); }});
    cases.push_back({"http_strip_crlf clean 64B", [&] { do_not_optimize(web::detail::has_crlf_or_nul(fx.clean_64)); }});
    cases.push_back({"http_parse_params form", [&] { do_not_optimize(web::parse_params(fx.form_body)); }});
    cases.push_back({"http_match_route 8-seg", [&] {
                         web::ParamMap params;
                         do_not_optimize(web::match_route("/users/:uid/posts/:pid/comments/:cid/replies/:rid",
                                                          "/users/42/posts/17/comments/99/replies/1", params));
                     }});

    cases.push_back({"hash_sha1 4KB", [&] { do_not_optimize(web::hash::sha1(fx.clean_4k)); }});
    cases.push_back({"hash_sha1 64KB", [&] { do_not_optimize(web::hash::sha1(fx.clean_64k)); }});
    cases.push_back({"hash_md5_hex 4KB", [&] { do_not_optimize(web::hash::md5_hex(fx.clean_4k)); }});
    cases.push_back({"fnv1a64 64KB", [&] { do_not_optimize(web::detail::fnv1a64(fx.clean_64k)); }});
    cases.push_back({"etag_hash 64KB", [&] { do_not_optimize(web::detail::etag_hash(fx.clean_64k)); }});
    cases.push_back({"crypto_encrypt 1KB", [&] { do_not_optimize(web::crypto::encrypt(fx.clean_1k)); }});
    cases.push_back({"crypto_decrypt 1KB", [&] { do_not_optimize(web::crypto::decrypt(fx.encrypted_1k)); }});
    cases.push_back({"crypto_secure_eq 64B", [&] { do_not_optimize(web::crypto::secure_eq(fx.token_a, fx.token_b)); }});
    cases.push_back({"cbor_decode cose_key", [&] { do_not_optimize(web::cbor::decode(fx.cbor_key)); }});

    cases.push_back({"gzip_compress html 4KB", [&] { do_not_optimize(web::detail::gzip_compress(fx.html_4k)); }});
    cases.push_back({"gzip_compress ascii 64KB", [&] { do_not_optimize(web::detail::gzip_compress(fx.clean_64k)); }});

    cases.push_back({"http_parse_request 10-hdr", [&] {
                         std::string pref = fx.raw_http_req;
                         do_not_optimize(web::parse_request(-1, nullptr, &pref));
                     }});
    cases.push_back({"http_parse_multipart 3KB", [&] {
                         web::ParamMap form;
                         do_not_optimize(
                             web::detail::parse_multipart(fx.multipart_body, fx.multipart_boundary, "/tmp", form));
                     }});
    cases.push_back({"http_route_dispatch 30", [&] {
                         web::ParamMap params;
                         bool matched = false;
                         for (const auto& pat : fx.route_patterns) {
                             if (web::match_route(pat, "/users/42/posts/17/comments/99/replies/1", params)) {
                                 matched = true;
                                 break;
                             }
                         }
                         do_not_optimize(matched);
                     }});
    cases.push_back({"http_route_index 30", [&] {
                         web::ParamMap params;
                         do_not_optimize(
                             fx.route_index->find(fx.routes, "/users/42/posts/17/comments/99/replies/1", params));
                     }});
    cases.push_back({"json_writer 40-obj", [&] {
                         revet::json::Writer w;
                         w.object().key("items").array();
                         for (int i = 0; i < 40; ++i) {
                             w.object()
                                 .field("id", i)
                                 .field("name", "item-name-value")
                                 .field("active", (i % 2) == 0)
                                 .field("score", 12.345 + static_cast<double>(i))
                                 .end();
                         }
                         w.end().end();
                         do_not_optimize(w.str());
                     }});
    cases.push_back(
        {"html_table 50-row", [&] {
             std::string rows;
             rows.reserve(8192);
             for (int i = 0; i < 50; ++i) {
                 rows += html::tr(" .row", html::td(" .num", i),
                                  html::td(" .name", html::a(html::attr.href("/users/42"), "Alice & Bob <dev>")),
                                  html::td(" .role", "Engineer"), html::td(" .status", html::span(" .ok", "Active")))
                             .str;
             }
             auto tbl = html::table(
                 " .data-table",
                 html::thead(html::tr(html::th("ID"), html::th("Name"), html::th("Role"), html::th("Status"))),
                 html::tbody(html::raw(std::move(rows))));
             do_not_optimize(tbl.str);
         }});
    cases.push_back({"html_buf_table 50-row", [&] {
                         html::Buf b(10240);
                         b.open("table").cls("data-table").gt();
                         b.raw("<thead><tr><th>ID</th><th>Name</th><th>Role</th><th>Status</th></tr></thead><tbody>");
                         for (int i = 0; i < 50; ++i) {
                             b.open("tr")
                                 .cls("row")
                                 .gt()
                                 .open("td")
                                 .cls("num")
                                 .gt()
                                 .text(i)
                                 .close("td")
                                 .open("td")
                                 .cls("name")
                                 .gt()
                                 .open("a")
                                 .href("/users/42")
                                 .gt()
                                 .text("Alice & Bob <dev>")
                                 .close("a")
                                 .close("td")
                                 .open("td")
                                 .cls("role")
                                 .gt()
                                 .text("Engineer")
                                 .close("td")
                                 .open("td")
                                 .cls("status")
                                 .gt()
                                 .open("span")
                                 .cls("ok")
                                 .gt()
                                 .text("Active")
                                 .close("span")
                                 .close("td")
                                 .close("tr");
                         }
                         b.close("tbody").close("table");
                         do_not_optimize(std::move(b).str());
                     }});
    cases.push_back({"html_standard_head", [&] {
                         auto h = html::standard_head({
                             .title = "Dashboard — Revet",
                             .description = "Fast C++23 web framework",
                             .theme_color = "#111827",
                             .icon = "/favicon.svg",
                             .theme_restore = true,
                             .htmx = true,
                             .optimistic = true,
                             .nonce = "abc123xyz789",
                         });
                         do_not_optimize(h.str);
                     }});
    cases.push_back({"svg_chart 50-bars", [&] {
                         std::string bars;
                         bars.reserve(4096);
                         for (int i = 0; i < 50; ++i) {
                             bars += svg::rect(svg::attr.x(i * 10), svg::attr.y(100 - (i % 80)), svg::attr.width(8),
                                               svg::attr.height(i % 80), svg::attr.rx(2), svg::attr.fill("#3b82f6"))
                                         .str;
                         }
                         auto chart = svg::svg(svg::attr.viewBox("0 0 500 100"), svg::attr.width("500"),
                                               svg::attr.height("100"), html::raw(std::move(bars)));
                         do_not_optimize(chart.str);
                     }});
    cases.push_back({"svg_buf_chart 50-bars", [&] {
                         html::Buf b(4096);
                         b.open("svg")
                             .attr_unchecked("viewBox", "0 0 500 100")
                             .attr_unchecked("width", "500")
                             .attr_unchecked("height", "100")
                             .gt();
                         for (int i = 0; i < 50; ++i) {
                             b.open("rect")
                                 .attr_unchecked("x", i * 10)
                                 .attr_unchecked("y", 100 - (i % 80))
                                 .attr_unchecked("width", 8)
                                 .attr_unchecked("height", i % 80)
                                 .attr_unchecked("rx", 2)
                                 .attr_unchecked("fill", "#3b82f6")
                                 .self_close();
                         }
                         b.close("svg");
                         do_not_optimize(std::move(b).str());
                     }});
    cases.push_back({"decimal_parse_add_fmt", [&] {
                         const auto a = revet::Decimal::parse("123456.7890");
                         const auto b = revet::Decimal::parse("98765.4321");
                         const auto c = (a + b) * revet::Decimal::parse("1.0825");
                         do_not_optimize(c.to_string());
                     }});
    cases.push_back({"time_iso_parse_ago", [&] {
                         const auto d = revet::time::parse_date("2026-11-08T12:30:00Z");
                         const auto s = revet::time::iso_date(*d);
                         const auto a = revet::time::ago(1'700'000'000'000LL, 1'700'500'000'000LL);
                         do_not_optimize(s);
                         do_not_optimize(a);
                     }});
    cases.push_back({"rate_limit_take hit", [&] {
                         static const auto t = web::rate_limit::Clock::now();
                         do_not_optimize(fx.limiter->take("10.0.0.17", t));
                     }});
    cases.push_back({"csrf_seal_unseal", [&] {
                         const auto s = web::csrf::seal_cookie(fx.csrf_token);
                         do_not_optimize(web::csrf::unseal_cookie(s));
                     }});
    cases.push_back({"otp_base32_totp", [&] {
                         const auto dec = web::otp::base32_decode(fx.otp_b32);
                         const auto enc = web::otp::base32_encode(dec);
                         const auto c = web::otp::code(dec, 56789012ULL);
                         do_not_optimize(enc);
                         do_not_optimize(c);
                     }});
    cases.push_back(
        {"validate_schema 5-field", [&] {
             static constexpr auto s = validate::schema(
                 validate::field("name", validate::required, validate::min_len<2>, validate::max_len<64>),
                 validate::field("email", validate::required,
                                 validate::regex<R"([a-zA-Z0-9._%+\-]+@[a-zA-Z0-9.\-]+\.[a-zA-Z]{2,})">),
                 validate::field("username", validate::required, validate::regex<R"([a-z0-9_]{3,24})">),
                 validate::field("slug", validate::required, validate::regex<R"([a-z0-9]+(?:-[a-z0-9]+)*)">),
                 validate::field("bio", validate::max_len<280>));
             do_not_optimize(validate::check(fx.valid_form, s));
         }});
    cases.push_back({"http_static_asset_gz", [&] {
                         do_not_optimize(
                             web::serve_static_asset(fx.static_req, fx.html_4k, "text/html", "public, max-age=3600"));
                     }});
    cases.push_back({"http_serve_file js 48KB gzip", [&] {
                         auto resp = web::detail::read_file(fx.js_path, "application/javascript");
                         web::detail::maybe_compress(fx.static_req, resp);
                         do_not_optimize(resp.body);
                     }});
    cases.push_back({"http_serve_file js 48KB 304", [&] {
                         auto resp = web::detail::read_file(fx.js_path, "application/javascript", "*");
                         do_not_optimize(resp.status);
                     }});
    cases.push_back(
        {"http_resolve_path css", [&] { do_not_optimize(web::detail::resolve_path("benchmarks/revet_perf.cpp")); }});
    cases.push_back(
        {"http_resolve_path missing", [&] { do_not_optimize(web::detail::resolve_path("css/no-such-file.css")); }});
    cases.push_back({"db_pg_params 6-arg", [&] {
                         const auto sql = db::postgres::detail::positional_sql(
                             "SELECT id, name FROM items WHERE org_id = ? AND score >= ? AND active = ? "
                             "AND price <= ? AND tag = ? AND owner_id = ? ORDER BY id LIMIT 50");
                         const auto p1 = db::postgres::detail::to_pg_param(std::int64_t{42});
                         const auto p2 = db::postgres::detail::to_pg_param(98.7654);
                         const auto p3 = db::postgres::detail::to_pg_param(true);
                         const auto p4 = db::postgres::detail::to_pg_param(revet::Decimal::parse("199.99"));
                         const auto p5 = db::postgres::detail::to_pg_param(std::string_view("featured"));
                         const auto p6 = db::postgres::detail::to_nullable_pg_param(std::optional<int>{7});
                         do_not_optimize(sql);
                         do_not_optimize(p1);
                         do_not_optimize(p2);
                         do_not_optimize(p3);
                         do_not_optimize(p4);
                         do_not_optimize(p5);
                         do_not_optimize(p6);
                     }});
    cases.push_back({"db_sqlite_select 50-row", [&] {
                         db::sqlite::Handle<db::Read> h(*fx.sqlite_pool);
                         const auto rows = h.query_as<std::int64_t, std::string, double, int>(
                             "SELECT id, name, score, active FROM items WHERE id >= ? ORDER BY id", 0);
                         do_not_optimize(rows.size());
                     }});
    cases.push_back({"db_sqlite_strings 50-row", [&] {
                         const db::sqlite::Handle<db::Read> h(*fx.sqlite_pool);
                         const auto rows =
                             h.query("SELECT id, name, score, active FROM items WHERE id >= ? ORDER BY id", 0);
                         do_not_optimize(rows.size());
                     }});
    cases.push_back({"db_sqlite_model 50-row", [&] {
                         // What a generated @revet:model query does: one struct per row, read in place.
                         struct Item {
                             std::int64_t id = 0;
                             std::string name;
                             double score = 0;
                             int active = 0;
                         };
                         const db::sqlite::Handle<db::Read> h(*fx.sqlite_pool);
                         const auto out = h.query_map(
                             "SELECT id, name, score, active FROM items WHERE id >= ? ORDER BY id",
                             [](const db::sqlite::Columns& c) -> Item {
                                 const auto id = c.integer(0);
                                 const auto score = c.real(2);
                                 const auto active = c.integer(3);
                                 return {.id = id ? *id : std::stoll(std::string(c.text(0))),
                                         .name = std::string(c.text(1)),
                                         .score = score ? *score : std::stod(std::string(c.text(2))),
                                         .active =
                                             static_cast<int>(active ? *active : std::stol(std::string(c.text(3))))};
                             },
                             0);
                         do_not_optimize(out.size());
                     }});
    cases.push_back({"db_sqlite_point select", [&, n = 0]() mutable {
                         db::sqlite::Handle<db::Read> h(*fx.sqlite_pool);
                         const auto active = h.scalar<std::int64_t>("SELECT active FROM items WHERE id = ?", n++ % 50);
                         do_not_optimize(active);
                     }});
    cases.push_back({"db_sqlite_count no-arg", [&] {
                         db::sqlite::Handle<db::Read> h(*fx.sqlite_pool);
                         const auto count = h.scalar<std::int64_t>("SELECT count(*) FROM items");
                         do_not_optimize(count);
                     }});
    cases.push_back({"db_sqlite_query no-arg 5-row", [&] {
                         const db::sqlite::Handle<db::Read> h(*fx.sqlite_pool);
                         const auto rows = h.query("SELECT id, name FROM items WHERE id < 5");
                         do_not_optimize(rows.size());
                     }});
    cases.push_back({"db_sqlite_write txn 2-update", [&, n = 0]() mutable {
                         db::sqlite::Handle<db::Write> h(*fx.sqlite_pool);
                         db::sqlite::Transaction tx(h);
                         h.exec("UPDATE items SET score = score + ? WHERE id = ?", 0.5, n % 50);
                         h.exec("UPDATE items SET score = score - ? WHERE id = ?", 0.5, n++ % 50);
                         tx.commit();
                     }});
    cases.push_back({"ui_accordion 10-item", [&] {
                         auto acc = ui::accordion(
                             {
                                 {"Item 1", html::p("Body content for item 1")},
                                 {"Item 2", html::p("Body content for item 2")},
                                 {"Item 3", html::p("Body content for item 3")},
                                 {"Item 4", html::p("Body content for item 4")},
                                 {"Item 5", html::p("Body content for item 5")},
                                 {"Item 6", html::p("Body content for item 6")},
                                 {"Item 7", html::p("Body content for item 7")},
                                 {"Item 8", html::p("Body content for item 8")},
                                 {"Item 9", html::p("Body content for item 9")},
                                 {"Item 10", html::p("Body content for item 10")},
                             },
                             "faq");
                         do_not_optimize(acc.str);
                     }});
    cases.push_back({"ui_tabs 5-tab", [&] {
                         auto t = ui::tabs("settings", {
                                                           {"general", "General", html::p("General settings")},
                                                           {"profile", "Profile", html::p("Profile settings")},
                                                           {"security", "Security", html::p("Security settings")},
                                                           {"billing", "Billing", html::p("Billing settings")},
                                                           {"api", "API Keys", html::p("API key management")},
                                                       });
                         do_not_optimize(t.str);
                     }});
    cases.push_back({"ui_modal", [&] {
                         auto m = ui::modal("confirm-del", html::span("Delete"), html::p("Are you sure?"));
                         do_not_optimize(m.str);
                     }});
    cases.push_back({"html_classes 5", [&] {
                         do_not_optimize(html::classes("card", "shadow-lg", "p-4", "rounded-xl", "bg-white").str);
                     }});
    return cases;
}

auto default_perf_dir() -> std::filesystem::path {
#ifdef REVET_PERF_DEFAULT_DIR
    return std::filesystem::path(REVET_PERF_DEFAULT_DIR);
#else
    return std::filesystem::current_path() / "build" / "perf";
#endif
}

auto fmt_ns(double ns) -> std::string {
    if (ns >= 1'000'000.0) {
        return std::format("{:.2f} ms", ns / 1'000'000.0);
    }
    if (ns >= 1'000.0) {
        return std::format("{:.2f} us", ns / 1'000.0);
    }
    return std::format("{:.1f} ns", ns);
}

auto save_snapshot(const std::filesystem::path& path, std::string_view name, std::span<const Stats> stats) -> bool {
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    revet::json::Writer w;
    w.object().field("name", name).key("benchmarks").array();
    for (const auto& s : stats) {
        w.object()
            .field("name", s.name)
            .field("mean_ns", s.mean_ns)
            .field("median_ns", s.median_ns)
            .field("stddev_ns", s.stddev_ns)
            .field("low_ns", s.low_ns)
            .field("high_ns", s.high_ns)
            .field("samples", s.samples)
            .end();
    }
    w.end().end();

    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) {
        return false;
    }
    out << w.str() << '\n';
    return static_cast<bool>(out);
}

auto load_snapshot(const std::filesystem::path& path) -> std::optional<std::vector<Stats>> {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return std::nullopt;
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    try {
        revet::json::Document doc(ss.str());
        auto root = doc.root();
        auto arr = static_cast<std::vector<revet::json::Value>>(root.at("benchmarks"));
        std::vector<Stats> out;
        out.reserve(arr.size());
        for (auto& item : arr) {
            Stats s;
            s.name = item.get("name", "");
            s.mean_ns = item.get<double>("mean_ns", 0.0);
            s.median_ns = item.get<double>("median_ns", 0.0);
            s.stddev_ns = item.get<double>("stddev_ns", 0.0);
            s.low_ns = item.get<double>("low_ns", 0.0);
            s.high_ns = item.get<double>("high_ns", 0.0);
            out.push_back(std::move(s));
        }
        return out;
    } catch (...) {
        return std::nullopt;
    }
}

auto print_compare(std::string_view base_name, const std::vector<Stats>& base, std::string_view cand_name,
                   const std::vector<Stats>& cand) -> int {
    struct Row {
        std::string name;
        std::string base_s;
        std::string cand_s;
        std::string sp_s;
        std::string delta_s;
        std::string sig;
    };
    std::vector<Row> rows;
    std::vector<double> ratios;

    for (const auto& b : base) {
        const auto it = std::ranges::find_if(cand, [&](const Stats& c) { return c.name == b.name; });
        if (it == cand.end()) {
            continue;
        }
        const auto& c = *it;
        const double speedup = c.mean_ns > 0.0 ? b.mean_ns / c.mean_ns : 0.0;
        const double delta = b.mean_ns > 0.0 ? (c.mean_ns - b.mean_ns) / b.mean_ns * 100.0 : 0.0;
        std::string sig = "~";
        if (c.high_ns < b.low_ns) {
            sig = "✅";
        } else if (c.low_ns > b.high_ns) {
            sig = "❌";
        }
        rows.push_back({b.name, fmt_ns(b.mean_ns), fmt_ns(c.mean_ns), std::format("{:.2f}x", speedup),
                        std::format("{:+.1f}%", delta), std::move(sig)});
        if (speedup > 0.0 && std::isfinite(speedup)) {
            ratios.push_back(speedup);
        }
    }
    if (rows.empty()) {
        std::println(stderr, "No overlapping benchmarks between {} and {}", base_name, cand_name);
        return 1;
    }

    std::size_t w0 = std::string_view("Benchmark").size();
    std::size_t w1 = base_name.size();
    std::size_t w2 = cand_name.size();
    for (const auto& r : rows) {
        w0 = std::max(w0, r.name.size());
        w1 = std::max(w1, r.base_s.size());
        w2 = std::max(w2, r.cand_s.size());
    }

    std::println("| {:<{}} | {:>{}} | {:>{}} | Speedup |  Delta | Sig |", "Benchmark", w0, base_name, w1, cand_name,
                 w2);
    std::println("|{}|{}:|{}:|--------:|-------:|:---:|", std::string(w0 + 2, '-'), std::string(w1 + 1, '-'),
                 std::string(w2 + 1, '-'));
    for (const auto& r : rows) {
        std::println("| {:<{}} | {:>{}} | {:>{}} | {:>7} | {:>6} | {:^3} |", r.name, w0, r.base_s, w1, r.cand_s, w2,
                     r.sp_s, r.delta_s, r.sig);
    }
    if (!ratios.empty()) {
        double log_sum = 0.0;
        for (const double r : ratios) {
            log_sum += std::log(r);
        }
        std::println("\nGeomean speedup ({} benchmarks): {:.2f}x", ratios.size(),
                     std::exp(log_sum / static_cast<double>(ratios.size())));
    }
    return 0;
}

auto run_benchmarks(std::span<const BenchCase> suite, std::string_view filter, std::size_t samples)
    -> std::vector<Stats> {
    std::vector<Stats> out;
    for (const auto& bc : suite) {
        if (!filter.empty() && !bc.name.contains(filter)) {
            continue;
        }
        out.push_back(measure_case(bc, samples));
    }
    return out;
}

auto run_profile(std::span<const BenchCase> suite, std::string_view filter, int seconds,
                 const std::filesystem::path& out_path, bool use_xctrace) -> int {
    std::vector<const BenchCase*> selected;
    for (const auto& bc : suite) {
        if (filter.empty() || bc.name.contains(filter)) {
            selected.push_back(&bc);
        }
    }
    if (selected.empty()) {
        std::println(stderr, "No benchmark matches filter '{}'", filter);
        return 1;
    }

    std::error_code ec;
    std::filesystem::create_directories(out_path.parent_path(), ec);
    std::string pid_str = std::to_string(::getpid());
    std::string sec_str = std::to_string(seconds);
    std::string out_str = out_path.string();

    const pid_t profiler = ::fork();
    if (profiler < 0) {
        std::println(stderr, "fork() failed");
        return 1;
    }
    if (profiler == 0) {
#ifdef __APPLE__
        if (use_xctrace) {
            std::string limit = sec_str + "s";
            std::array<char*, 10> argv = {
                const_cast<char*>("xcrun"),
                const_cast<char*>("xctrace"),
                const_cast<char*>("record"),
                const_cast<char*>("--template"),
                const_cast<char*>("Time Profiler"),
                const_cast<char*>("--attach"),
                pid_str.data(),
                const_cast<char*>("--time-limit"),
                limit.data(),
                nullptr,
            };
            ::execvp("xcrun", argv.data());
        } else {
            std::array<char*, 6> argv = {
                const_cast<char*>("sample"), pid_str.data(), sec_str.data(),
                const_cast<char*>("-f"),     out_str.data(), nullptr,
            };
            ::execvp("sample", argv.data());
        }
#else
        (void)use_xctrace;
        std::array<char*, 9> argv = {
            const_cast<char*>("perf"),
            const_cast<char*>("record"),
            const_cast<char*>("-g"),
            const_cast<char*>("-p"),
            pid_str.data(),
            const_cast<char*>("-o"),
            out_str.data(),
            const_cast<char*>("--"),
            const_cast<char*>("sleep"),
        };
        (void)argv;
        std::array<char*, 11> perf_argv = {
            const_cast<char*>("perf"),
            const_cast<char*>("record"),
            const_cast<char*>("-g"),
            const_cast<char*>("-p"),
            pid_str.data(),
            const_cast<char*>("-o"),
            out_str.data(),
            const_cast<char*>("--"),
            const_cast<char*>("sleep"),
            sec_str.data(),
            nullptr,
        };
        ::execvp("perf", perf_argv.data());
#endif
        _exit(127);
    }

    const auto deadline = Clock::now() + std::chrono::seconds(seconds) + std::chrono::milliseconds(300);
    std::uint64_t loops = 0;
    while (Clock::now() < deadline) {
        for (const auto* bc : selected) {
            bc->fn();
        }
        ++loops;
    }

    int status = 0;
    ::waitpid(profiler, &status, 0);
    std::println("Profiled {} benchmark(s) ({} loops) -> {}", selected.size(), loops, out_str);
    return WIFEXITED(status) ? WEXITSTATUS(status) : 1;
}

void print_usage() {
    std::println("Usage:\n"
                 "  revet_perf list\n"
                 "  revet_perf save <name> [--filter <substr>] [--samples N] [--dir <path>]\n"
                 "  revet_perf compare <base> <cand> [--dir <path>]\n"
                 "  revet_perf run <base> [--name <cand>] [--filter <substr>] [--samples N] [--dir <path>]\n"
                 "  revet_perf profile <filter> [--seconds N] [--out <path>] [--xctrace]");
}

} // namespace

auto main(int argc, char** argv) -> int {
    const std::span<char*> args(argv, static_cast<std::size_t>(argc));
    if (args.size() < 2) {
        print_usage();
        return 1;
    }

    const std::string_view cmd = args[1];
    std::filesystem::path perf_dir = default_perf_dir();
    std::string filter;
    std::string cand_name = "current";
    std::size_t samples = 50;
    int seconds = 5;
    std::filesystem::path profile_out;
    bool use_xctrace = false;

    std::vector<std::string_view> pos;
    for (std::size_t i = 2; i < args.size(); ++i) {
        const std::string_view a = args[i];
        if (a == "--filter" && i + 1 < args.size()) {
            filter = args[++i];
        } else if (a == "--name" && i + 1 < args.size()) {
            cand_name = args[++i];
        } else if (a == "--dir" && i + 1 < args.size()) {
            perf_dir = args[++i];
        } else if (a == "--samples" && i + 1 < args.size()) {
            samples = std::max<std::size_t>(5, std::stoull(args[++i]));
        } else if (a == "--seconds" && i + 1 < args.size()) {
            seconds = std::max(1, std::stoi(args[++i]));
        } else if (a == "--out" && i + 1 < args.size()) {
            profile_out = args[++i];
        } else if (a == "--xctrace") {
            use_xctrace = true;
        } else {
            pos.push_back(a);
        }
    }

    if (cmd == "compare") {
        if (pos.size() < 2) {
            print_usage();
            return 1;
        }
        const auto base = load_snapshot(perf_dir / (std::string(pos[0]) + ".json"));
        const auto cand = load_snapshot(perf_dir / (std::string(pos[1]) + ".json"));
        if (!base || !cand) {
            std::println(stderr, "Failed to load snapshot(s) from {}", perf_dir.string());
            return 1;
        }
        return print_compare(pos[0], *base, pos[1], *cand);
    }

    Fixtures fx;
    const auto suite = build_suite(fx);

    if (cmd == "list") {
        for (const auto& bc : suite) {
            std::println("{}", bc.name);
        }
        return 0;
    }

    if (cmd == "save") {
        if (pos.empty()) {
            print_usage();
            return 1;
        }
        const auto stats = run_benchmarks(suite, filter, samples);
        const auto path = perf_dir / (std::string(pos[0]) + ".json");
        if (!save_snapshot(path, pos[0], stats)) {
            std::println(stderr, "Failed to write {}", path.string());
            return 1;
        }
        std::println("Saved {} ({} benchmarks)", path.string(), stats.size());
        return 0;
    }

    if (cmd == "run") {
        if (pos.empty()) {
            print_usage();
            return 1;
        }
        const auto base = load_snapshot(perf_dir / (std::string(pos[0]) + ".json"));
        if (!base) {
            std::println(stderr, "Missing baseline: {}", (perf_dir / (std::string(pos[0]) + ".json")).string());
            return 1;
        }
        const auto stats = run_benchmarks(suite, filter, samples);
        const auto path = perf_dir / (cand_name + ".json");
        (void)save_snapshot(path, cand_name, stats);
        return print_compare(pos[0], *base, cand_name, stats);
    }

    if (cmd == "profile") {
        const std::string_view pfilter = pos.empty() ? std::string_view(filter) : pos[0];
        if (profile_out.empty()) {
#ifdef __APPLE__
            profile_out = perf_dir / (use_xctrace ? "profile.trace" : "profile.sample.txt");
#else
            profile_out = perf_dir / "perf.data";
#endif
        }
        return run_profile(suite, pfilter, seconds, profile_out, use_xctrace);
    }

    print_usage();
    return 1;
}
