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
#ifdef REVET_DB_POSTGRES
#include <revet/db/postgres.hpp>
#endif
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
#include <revet/security.hpp>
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

#include "perf_e2e.hpp"
#include "perf_flame.hpp"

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

// Script-like text of about `bytes`: words from a small vocabulary, so it compresses as a real script does.
auto make_script(std::size_t bytes, std::uint32_t seed) -> std::string {
    constexpr std::array<std::string_view, 16> words = {
        "function", "return",  "const ", "element", "(event)", " => {",   "document.", "querySelector",
        "if (",     "} else ", "this.",  "length",  "=== ",    "null;\n", "value",     "addEventListener"};
    std::string js;
    std::uint32_t x = seed;
    while (js.size() < bytes) {
        x = (x * 1664525U) + 1013904223U;
        js += words.at((x >> 13U) % words.size());
        js += static_cast<char>('a' + ((x >> 20U) % 26U));
    }
    return js;
}

// A CBOR map of `n` entries, n <= 256: keys 0..n-1, every value 0.
auto make_cbor_map(std::size_t n) -> std::string {
    std::string out;
    if (n < 24) {
        out.push_back(static_cast<char>(0xa0U | n));
    } else {
        out.push_back(static_cast<char>(0xb9U));
        out.push_back(static_cast<char>(n >> 8U));
        out.push_back(static_cast<char>(n & 0xffU));
    }
    for (std::size_t i = 0; i < n; ++i) {
        if (i >= 24) {
            out.push_back(static_cast<char>(0x18U));
        }
        out.push_back(static_cast<char>(i));
        out.push_back('\0');
    }
    return out;
}

// One form field named "f" holding `value`.
auto make_multipart(std::string_view boundary, std::string_view value) -> std::string {
    return std::format("--{}\r\nContent-Disposition: form-data; name=\"f\"\r\n\r\n{}\r\n--{}--\r\n", boundary, value,
                       boundary);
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
                               "Host: example.com\r\n"
                               "User-Agent: Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) AppleWebKit/537.36\r\n"
                               "Accept: text/html,application/xhtml+xml,application/xml;q=0.9,*/*;q=0.8\r\n"
                               "Accept-Encoding: gzip, deflate, br\r\n"
                               "Accept-Language: en-US,en;q=0.9\r\n"
                               "Connection: keep-alive\r\n"
                               "Cache-Control: no-cache\r\n"
                               "HX-Request: true\r\n"
                               "HX-Current-URL: https://example.com/users/42\r\n"
                               "Cookie: session=abc123def456; theme=dark; _csrf=deadbeef0123456789\r\n"
                               "\r\n";
    // What Chrome sends for a same-origin htmx request behind a proxy.
    std::string raw_browser_req =
        "GET /notes/42?tab=history HTTP/1.1\r\n"
        "Host: app.example.com\r\n"
        "Connection: keep-alive\r\n"
        "sec-ch-ua: \"Chromium\";v=\"130\", \"Google Chrome\";v=\"130\", \"Not?A_Brand\";v=\"99\"\r\n"
        "HX-Request: true\r\n"
        "HX-Current-URL: https://app.example.com/notes\r\n"
        "HX-Target: main\r\n"
        "sec-ch-ua-mobile: ?0\r\n"
        "User-Agent: Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) AppleWebKit/537.36 (KHTML, like Gecko) "
        "Chrome/130.0.0.0 Safari/537.36\r\n"
        "sec-ch-ua-platform: \"macOS\"\r\n"
        "Accept: */*\r\n"
        "Sec-Fetch-Site: same-origin\r\n"
        "Sec-Fetch-Mode: cors\r\n"
        "Sec-Fetch-Dest: empty\r\n"
        "Referer: https://app.example.com/notes\r\n"
        "Accept-Encoding: gzip, deflate, br, zstd\r\n"
        "Accept-Language: en-US,en;q=0.9\r\n"
        "X-Forwarded-For: 198.51.100.50\r\n"
        "X-Forwarded-Proto: https\r\n"
        "Cookie: revet_session=Zm9vYmFyYmF6cXV4Zm9vYmFyYmF6cXV4Zm9vYmFyYmF6cXV4Zm9vYmFy; "
        "revet_csrf=YmF6cXV4Zm9vYmFyYmF6cXV4Zm9vYmFyYmF6cXV4Zm9vYmFyYmF6cXV4; theme=dark\r\n"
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

    // cx_* inputs: each algorithm whose cost can grow faster than its input, at two sizes.
    using Views = std::vector<std::pair<std::string_view, std::string_view>>;
    std::vector<web::Route> static_routes_30;
    std::vector<web::Route> static_routes_300;
    std::vector<web::Route> param_routes_20;
    std::vector<web::Route> param_routes_200;
    std::optional<web::detail::RouteIndex> param_index_20;
    std::optional<web::detail::RouteIndex> param_index_200;
    std::string leaf_2k = make_repeated("<p>leaf text 0123456789</p>", 2048);
    std::string json_1k = make_repeated(R"({"id":123,"name":"Alice","tags":["a","b"],"ok":true},)", 1100);
    std::string json_16k = make_repeated(json_1k, 16384);
    web::ParamMap headers_4;
    web::ParamMap headers_32;
    // A boundary of dashes against a value made of line breaks and dashes: every line is the part
    // separator up to its last byte, the nearest a value can come to matching without matching.
    std::string hostile_boundary = std::string(69, '-') + "x";
    std::string hostile_multipart =
        make_multipart(hostile_boundary, make_repeated("\r\n" + std::string(70, '-'), 48UL * 1024UL));
    std::string plain_multipart =
        make_multipart(hostile_boundary, make_repeated("Body line 0123456789\n", 48UL * 1024UL));
    std::string cbor_map_16 = make_cbor_map(16);
    std::string cbor_map_256 = make_cbor_map(256);
    std::vector<std::string> view_keys;
    Views views_32_reversed;
    Views views_33_reversed;
    std::vector<std::string> churn_sql;
    std::vector<std::string> cx_files; // serve 4 KB, serve 768 KB, pair a, pair b, third c

    ~Fixtures() {
        for (const auto& f : cx_files) {
            std::error_code ec;
            std::filesystem::remove(f, ec);
        }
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
        headers.data["host"] = "example.com";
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
        web::crypto::freeze_key(); // as web::listen does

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

        const auto routes_of = [](std::size_t n, std::string_view pattern) -> std::vector<web::Route> {
            std::vector<web::Route> out(n);
            for (std::size_t i = 0; i < n; ++i) {
                out.at(i).path = std::vformat(pattern, std::make_format_args(i));
            }
            return out;
        };
        static_routes_30 = routes_of(30, "/section{0}/page{0}");
        static_routes_300 = routes_of(300, "/section{0}/page{0}");
        // Every route has four segments, so all of them land in one bucket of the index.
        param_routes_20 = routes_of(20, "/r{}/:id/items/:item");
        param_routes_200 = routes_of(200, "/r{}/:id/items/:item");
        param_index_20.emplace(param_routes_20);
        param_index_200.emplace(param_routes_200);

        for (int i = 0; i < 32; ++i) {
            (i < 4 ? headers_4 : headers_32).data[std::format("X-Custom-Header-{:02}", i)] = "value";
        }
        for (int i = 0; i < 4; ++i) {
            headers_32.data[std::format("X-Custom-Header-{:02}", i)] = "value";
        }

        // 33 keys that share their first 8 bytes, given in descending order: the most moves an
        // insertion sort can make, and no help from comparing a prefix word.
        for (int i = 0; i < 33; ++i) {
            view_keys.push_back(std::format("x-header-{:02}", i));
        }
        for (int i = 32; i >= 0; --i) {
            views_33_reversed.emplace_back(view_keys.at(static_cast<std::size_t>(i)), "v");
            if (i < 32) {
                views_32_reversed.emplace_back(view_keys.at(static_cast<std::size_t>(i)), "v");
            }
        }

        for (const std::string* m : {&cbor_map_16, &cbor_map_256}) {
            if (!web::cbor::decode(*m)) {
                std::println(stderr, "cx: the CBOR map fixture does not decode");
                std::exit(1);
            }
        }

        // Twice the statement cache's default capacity, so a round over them all never finds one kept.
        for (int i = 0; i < 256; ++i) {
            churn_sql.push_back(std::format("SELECT id FROM items WHERE id = ? AND {} > 0", 1000 + i));
        }

        const auto write_script = [&](std::string_view tag, std::size_t bytes, std::uint32_t seed) -> void {
            cx_files.push_back(std::format("/tmp/revet_perf_cx_{}_{}.js", tag, ::getpid()));
            std::ofstream(cx_files.back(), std::ios::binary) << make_script(bytes, seed);
        };
        write_script("4k", 4UL * 1024UL, 1);
        write_script("768k", 768UL * 1024UL, 2);
        write_script("a", 60UL * 1024UL, 3);
        write_script("b", 60UL * 1024UL, 4);
        write_script("c", 60UL * 1024UL, 5);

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
        // REVET_PERF_SQLITE_PRAGMAS="PRAGMA mmap_size=268435456;" tries connection settings A/B.
        if (const char* pragmas = std::getenv("REVET_PERF_SQLITE_PRAGMAS"); pragmas != nullptr) {
            db::sqlite::on_open(
                [p = std::string(pragmas)](sqlite3* c) { sqlite3_exec(c, p.c_str(), nullptr, nullptr, nullptr); });
        }
        sqlite_pool = std::make_unique<db::sqlite::Pool>(sqlite_path, 1);
        {
            db::sqlite::Handle<db::Write> h(*sqlite_pool);
            h.exec("CREATE TABLE items (id INTEGER PRIMARY KEY, name TEXT NOT NULL, score REAL, active INTEGER)");
            for (int i = 0; i < 50; ++i) {
                h.exec("INSERT INTO items (id, name, score, active) VALUES (?, ?, ?, ?)", i, "item-name-value",
                       12.345 + static_cast<double>(i), i % 2);
            }
            // A typical app table: 5k rows, secondary index, a child table.
            h.exec("CREATE TABLE users (id INTEGER PRIMARY KEY, email TEXT NOT NULL UNIQUE, name TEXT, created TEXT)");
            h.exec("CREATE TABLE events (id INTEGER PRIMARY KEY, user_id INTEGER NOT NULL, kind TEXT, amount REAL)");
            h.exec("CREATE INDEX events_user ON events(user_id)");
            db::sqlite::Transaction tx(h);
            for (int i = 0; i < 5000; ++i) {
                h.exec("INSERT INTO users (id, email, name, created) VALUES (?, ?, ?, ?)", i,
                       std::format("user{}@example.com", i), std::format("User {}", i), "2026-12-01T10:00:00Z");
                for (int j = 0; j < 4; ++j) {
                    h.exec("INSERT INTO events (user_id, kind, amount) VALUES (?, ?, ?)", i, j % 2 ? "buy" : "view",
                           static_cast<double>(j) * 1.5);
                }
            }
            tx.commit();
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
    cases.push_back({"mw_security_headers", [&] {
                         static const web::Middleware mw = web::security::middleware();
                         static const web::Request req;
                         static const web::Next next = [] { return web::Response{.body = "ok"}; };
                         do_not_optimize(mw(req, next));
                     }});
    cases.push_back({"mw_csrf_get valid-cookie", [&] {
                         static const web::Request req = [&] {
                             web::Request r;
                             r.path = web::Url(std::string("/page"));
                             r.cookies.data[std::string(web::csrf::k_cookie_name)] = fx.csrf_sealed;
                             return r;
                         }();
                         static const web::Next next = [] { return web::Response{.body = "ok"}; };
                         web::Context::current().reset();
                         do_not_optimize(web::csrf::middleware(req, next));
                     }});
    cases.push_back({"http_parse_request browser", [&] {
                         std::string pref = fx.raw_browser_req;
                         do_not_optimize(web::parse_request(-1, nullptr, &pref));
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
    cases.push_back({"db_sqlite_point_lookup", [&] {
                         static int k = 0;
                         db::sqlite::Handle<db::Read> h(*fx.sqlite_pool);
                         const auto rows = h.query_as<std::int64_t, std::string, std::string>(
                             "SELECT id, email, name FROM users WHERE id = ?", (k++ * 7919) % 5000);
                         do_not_optimize(rows.size());
                     }});
    cases.push_back({"db_sqlite_10_queries_per_req", [&] {
                         // A page that issues several small queries (user, counts, lists), as real apps do.
                         static int k = 0;
                         db::sqlite::Handle<db::Read> h(*fx.sqlite_pool);
                         for (int q = 0; q < 10; ++q) {
                             const int id = (k++ * 7919) % 5000;
                             if (q % 2 == 0) {
                                 do_not_optimize(h.scalar<std::int64_t>(
                                     "SELECT count(*) FROM events WHERE user_id = ? AND kind = 'buy'", id));
                             } else {
                                 do_not_optimize(h.query("SELECT email, name FROM users WHERE email = ?",
                                                         std::format("user{}@example.com", id))
                                                     .size());
                             }
                         }
                     }});
    cases.push_back({"db_sqlite_10_queries read_tx", [&] {
                         // The same page with its reads in one transaction.
                         static int k = 0;
                         const db::sqlite::Handle<db::Read> h(*fx.sqlite_pool);
                         h.read_tx([&] {
                             for (int q = 0; q < 10; ++q) {
                                 const int id = (k++ * 7919) % 5000;
                                 if (q % 2 == 0) {
                                     do_not_optimize(h.scalar<std::int64_t>(
                                         "SELECT count(*) FROM events WHERE user_id = ? AND kind = 'buy'", id));
                                 } else {
                                     do_not_optimize(h.query("SELECT email, name FROM users WHERE email = ?",
                                                             std::format("user{}@example.com", id))
                                                         .size());
                                 }
                             }
                         });
                     }});
    cases.push_back({"db_sqlite_insert_txn 20", [&] {
                         db::sqlite::Handle<db::Write> h(*fx.sqlite_pool);
                         db::sqlite::Transaction tx(h);
                         for (int i = 0; i < 20; ++i) {
                             h.exec("INSERT INTO events (user_id, kind, amount) VALUES (?, ?, ?)", i, "bench", 1.0);
                         }
                         h.exec("DELETE FROM events WHERE kind = 'bench'");
                         tx.commit();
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

    // ── End-to-end HTTP over loopback (forked server, started on first use) ──
    struct E2E {
        revet_perf::e2e::ServerProc server;
        std::optional<revet_perf::e2e::Client> client;
        revet_perf::e2e::Session session;
        std::string get_plain_bare, get_plain_app, get_page_app, get_page_app_gz, get_json_app, get_params_app, get_404,
            get_plain_app_close, post_form_app, get_me_app, get_items_htmx, get_api_me;
        auto ok() -> bool {
            if (client) {
                return true;
            }
            if (!server.start()) {
                std::println(stderr, "e2e: server failed to start");
                std::exit(1);
            }
            namespace e = revet_perf::e2e;
            auto s = e::make_session(server.port());
            if (!s) {
                std::println(stderr, "e2e: could not get CSRF session");
                std::exit(1);
            }
            session = std::move(*s);
            get_plain_bare = e::get_req("/bare/plain");
            get_plain_app = e::get_req("/app/plain", false, session.cookie);
            get_page_app = e::get_req("/app/page", false, session.cookie);
            get_page_app_gz = e::get_req("/app/page", true, session.cookie);
            get_json_app = e::get_req("/app/json", true, session.cookie);
            get_params_app = e::get_req("/app/users/42/posts/7", false, session.cookie);
            get_404 = e::get_req("/nope/not/here");
            get_plain_app_close = get_plain_app;
            get_plain_app_close.replace(get_plain_app_close.find("keep-alive"), 10, "close");
            post_form_app = e::post_req("/app/form", "name=Alice+Smith&email=alice%40example.com&note=hello+world",
                                        session.cookie, session.token);
            client.emplace(server.port());
            // Sign in: the session cookie rides along with the CSRF cookie, as in a browser.
            if (client->roundtrip(e::get_req("/app/signin", false, session.cookie)) != 200) {
                std::println(stderr, "e2e: sign-in failed");
                std::exit(1);
            }
            const std::string cookies = std::format("{}; _cw_Session={}", session.cookie, client->last_body());
            get_me_app = e::get_req("/app/me", false, cookies);
            get_items_htmx = e::htmx_get_req("/app/items", cookies, "items");
            if (client->roundtrip(e::get_req("/api/token")) != 200) {
                std::println(stderr, "e2e: token failed");
                std::exit(1);
            }
            get_api_me = e::bearer_get_req("/api/me", client->last_body());
            // Each new case must do the work its name says, not answer 401.
            const auto expect = [&](const std::string& req, std::string_view want, std::string_view enc) -> void {
                if (client->roundtrip(req) != 200 || client->last_header("content-encoding") != enc ||
                    (!want.empty() && !client->last_body().contains(want))) {
                    std::println(stderr, "e2e: unexpected response to {}", req.substr(0, req.find('\r')));
                    std::exit(1);
                }
            };
            expect(get_me_app, "Signed in as User 3", "");
            expect(get_items_htmx, "", "gzip");
            expect(get_api_me, R"({"user":"user-3"})", "");
            return true;
        }
        void hit(const std::string& req, int want) {
            (void)ok();
            const int st = client->roundtrip(req);
            if (st != want) {
                std::println(stderr, "e2e: expected {} got {}", want, st);
                std::exit(1);
            }
        }
    };
    static E2E e2e;
    // ── cx_*: cost against input size, for each algorithm that is not linear or constant ──────
    // Each pair differs only in the size named, so the ratio between the two shows the growth.
    // The helpers are copied into each case: the cases outlive this function.
    const auto find_static = [](const std::vector<web::Route>& routes, std::string_view path) -> void {
        web::ParamMap params;
        do_not_optimize(web::find_route(routes, path, params));
    };
    // The index is checked against the route table on every call: constant work would cost the same at 300.
    cases.push_back({"cx_find_route static, 30 routes",
                     [&fx, find_static] { find_static(fx.static_routes_30, "/section7/page7"); }});
    cases.push_back({"cx_find_route static, 300 routes",
                     [&fx, find_static] { find_static(fx.static_routes_300, "/section7/page7"); }});

    // The lookup the server makes for each request, on a static and a parameterized path among 300 routes.
    cases.push_back({"cx_route_dispatch static, 300 routes", [&fx] {
                         web::ParamMap params;
                         do_not_optimize(web::detail::find_route_with(fx.static_routes_300, "/section7/page7", params,
                                                                      web::detail::RouteIndex::Params::borrowed));
                     }});

    // The index alone, without the table check: a static path among 300.
    cases.push_back({"cx_route_index static hit, 300 routes", [&fx] {
                         static const web::detail::RouteIndex index(fx.static_routes_300);
                         web::ParamMap params;
                         do_not_optimize(index.find(fx.static_routes_300, "/section7/page7", params));
                     }});

    // The route matched is the last of its depth: a trie would not care how many come before it.
    cases.push_back({"cx_route_index last of 20 at one depth", [&] {
                         web::ParamMap params;
                         do_not_optimize(fx.param_index_20->find(fx.param_routes_20, "/r19/42/items/7", params,
                                                                 web::detail::RouteIndex::Params::borrowed));
                     }});
    cases.push_back({"cx_route_index last of 200 at one depth", [&] {
                         web::ParamMap params;
                         do_not_optimize(fx.param_index_200->find(fx.param_routes_200, "/r199/42/items/7", params,
                                                                  web::detail::RouteIndex::Params::borrowed));
                     }});

    // The same 2 KB leaf wrapped in 4 or 64 divs. One buffer would copy the leaf once either way.
    const auto nest = [&fx](int depth) -> void {
        html::Node n = html::raw(fx.leaf_2k);
        for (int i = 0; i < depth; ++i) {
            n = html::div(std::move(n));
        }
        do_not_optimize(n.str);
    };
    cases.push_back({"cx_html_nest 2KB leaf, depth 4", [nest] { nest(4); }});
    cases.push_back({"cx_html_nest 2KB leaf, depth 64", [nest] { nest(64); }});

    // A file already in the cache: handing out the cached body would not depend on its size.
    const auto serve = [&fx](const std::string& path) -> void {
        auto resp = web::detail::read_file(path, "application/javascript");
        web::detail::maybe_compress(fx.static_req, resp);
        do_not_optimize(resp.body);
    };
    cases.push_back({"cx_serve_file cached, 4KB", [&fx, serve] { serve(fx.cx_files.at(0)); }});
    cases.push_back({"cx_serve_file cached, 768KB", [&fx, serve] { serve(fx.cx_files.at(1)); }});

    // Per byte, the 1 KB body should cost what the 16 KB one does. What it costs beyond that is per stream.
    cases.push_back({"cx_gzip json 1KB", [&] { do_not_optimize(web::detail::gzip_compress(fx.json_1k)); }});
    cases.push_back({"cx_gzip json 16KB", [&] { do_not_optimize(web::detail::gzip_compress(fx.json_16k)); }});

    cases.push_back({"cx_has_header_ci miss, 4 headers",
                     [&] { do_not_optimize(web::detail::has_header_ci(fx.headers_4, "Content-Encoding")); }});
    cases.push_back({"cx_has_header_ci miss, 32 headers",
                     [&] { do_not_optimize(web::detail::has_header_ci(fx.headers_32, "Content-Encoding")); }});

    // Two bodies of one size and one boundary. The hostile one is near matches end to end; a search that
    // stays linear costs a small multiple of the plain one, never one that grows with the boundary's length.
    const auto multipart = [&fx](const std::string& body) -> void {
        web::ParamMap form;
        do_not_optimize(web::detail::parse_multipart(body, fx.hostile_boundary, "/tmp", form));
    };
    cases.push_back({"cx_multipart 48KB plain value", [&fx, multipart] { multipart(fx.plain_multipart); }});
    cases.push_back({"cx_multipart 48KB hostile value", [&fx, multipart] { multipart(fx.hostile_multipart); }});

    // 256 entries is the most the decoder accepts; each key is checked against the ones before it.
    cases.push_back({"cx_cbor_decode map 16", [&] { do_not_optimize(web::cbor::decode(fx.cbor_map_16)); }});
    cases.push_back({"cx_cbor_decode map 256", [&] { do_not_optimize(web::cbor::decode(fx.cbor_map_256)); }});

    // 32 is the last size sorted by insertion, 33 the first sorted by stable_sort.
    const auto sort_views = [](const Fixtures::Views& from) -> void {
        static Fixtures::Views scratch; // reused: the copy must not allocate inside the measurement
        scratch = from;
        web::sort_dedup_views(scratch);
        do_not_optimize(scratch.size());
    };
    cases.push_back({"cx_sort_headers 32 reversed", [&fx, sort_views] { sort_views(fx.views_32_reversed); }});
    cases.push_back({"cx_sort_headers 33 reversed", [&fx, sort_views] { sort_views(fx.views_33_reversed); }});

    // One statement text asked for again and again, then 256 texts in turn through a cache that keeps 128:
    // the second pays a prepare and an eviction on every call.
    cases.push_back({"cx_stmt_cache 1 text, always kept", [&] {
                         const db::sqlite::Handle<db::Read> h(*fx.sqlite_pool);
                         do_not_optimize(h.query(fx.churn_sql.front(), 1).size());
                     }});
    cases.push_back({"cx_stmt_cache 256 texts, never kept", [&] {
                         static std::size_t next = 0;
                         const db::sqlite::Handle<db::Read> h(*fx.sqlite_pool);
                         do_not_optimize(h.query(fx.churn_sql.at(next++ % fx.churn_sql.size()), 1).size());
                     }});

    // The statement cache on its own, without SQLite preparing anything: 128 held, each asked for in
    // turn (every lookup a hit that moves its entry to the front), and 256 scripts in turn through room for
    // 128 (every call a miss, an eviction and an insert). Scripts hold no statement, so nothing is prepared.
    const auto stmt_texts = [] -> const std::vector<std::string>& {
        static const std::vector<std::string> texts = [] {
            std::vector<std::string> out;
            for (int i = 0; i < 256; ++i) {
                out.push_back(std::format("SELECT id, kind, payload FROM items WHERE kind = 'k{}' AND id > ?;", i));
            }
            return out;
        }();
        return texts;
    };
    cases.push_back({"cx_stmt_cache lookup, 128 held", [stmt_texts] {
                         static sqlite3* const conn = [] {
                             sqlite3* c = nullptr;
                             sqlite3_open(":memory:", &c);
                             sqlite3_exec(c, "CREATE TABLE items (id INTEGER, kind TEXT, payload TEXT);", nullptr,
                                          nullptr, nullptr);
                             return c;
                         }();
                         static db::sqlite::detail::StmtCache cache(128);
                         static const bool filled = [stmt_texts] {
                             for (std::size_t i = 0; i < 128; ++i) {
                                 sqlite3_stmt* stmt = nullptr;
                                 const std::string& sql = stmt_texts().at(i);
                                 sqlite3_prepare_v2(conn, sql.c_str(), -1, &stmt, nullptr);
                                 (void)cache.put(sql, stmt, false);
                             }
                             return true;
                         }();
                         static std::size_t next = 0;
                         do_not_optimize(filled);
                         do_not_optimize(cache.find(stmt_texts()[next++ % 128]));
                     }});
    cases.push_back({"cx_stmt_cache evict, 256 through 128", [stmt_texts] {
                         static db::sqlite::detail::StmtCache cache(128);
                         static std::size_t next = 0;
                         const std::string& sql = stmt_texts()[next++ % 256];
                         if (cache.find(sql) == nullptr) {
                             do_not_optimize(cache.put(sql, nullptr, true));
                         }
                     }});

    // Two 60 KB scripts served in turn. Under a limit that holds only one, each store empties the cache,
    // so both are read and compressed again every time.
    cases.push_back({"cx_file_cache 2 files, limit holds both", [&fx, serve] {
                         serve(fx.cx_files.at(2));
                         serve(fx.cx_files.at(3));
                     }});
    cases.push_back({"cx_file_cache 2 files, limit holds one", [&fx, serve] {
                         static bool emptied = false;
                         if (!std::exchange(emptied, true)) {
                             // A lower limit only acts when a file is stored, so start with nothing kept.
                             web::detail::FileCache::instance().clear();
                         }
                         const std::size_t saved = web::config::file_cache_bytes();
                         web::config::file_cache_bytes(100UL * 1024UL);
                         serve(fx.cx_files.at(2));
                         serve(fx.cx_files.at(3));
                         web::config::file_cache_bytes(saved);
                     }});

    // Three 60 KB scripts under a limit that holds two, one of them asked for every other time. A cache
    // that drops the file used longest ago keeps the busy one; one that empties itself reads it again.
    cases.push_back({"cx_file_cache 3 files, limit holds two, one busy", [&fx, serve] {
                         static bool emptied = false;
                         if (!std::exchange(emptied, true)) {
                             web::detail::FileCache::instance().clear();
                         }
                         const std::size_t saved = web::config::file_cache_bytes();
                         web::config::file_cache_bytes(180UL * 1024UL);
                         serve(fx.cx_files.at(2));
                         serve(fx.cx_files.at(3));
                         serve(fx.cx_files.at(2));
                         serve(fx.cx_files.at(4));
                         web::config::file_cache_bytes(saved);
                     }});

    cases.push_back({"e2e_rtt bare/plain", [&] { e2e.hit(e2e.get_plain_bare, 200); }});
    cases.push_back({"e2e_rtt app/plain", [&] { e2e.hit(e2e.get_plain_app, 200); }});
    cases.push_back({"e2e_rtt app/params", [&] { e2e.hit(e2e.get_params_app, 200); }});
    cases.push_back({"e2e_rtt app/json gz", [&] { e2e.hit(e2e.get_json_app, 200); }});
    cases.push_back({"e2e_rtt app/page", [&] { e2e.hit(e2e.get_page_app, 200); }});
    cases.push_back({"e2e_rtt app/page gz", [&] { e2e.hit(e2e.get_page_app_gz, 200); }});
    cases.push_back({"e2e_rtt app/post form", [&] { e2e.hit(e2e.post_form_app, 200); }});
    cases.push_back({"e2e_rtt 404", [&] { e2e.hit(e2e.get_404, 404); }});
    cases.push_back({"e2e_conn_close app/plain", [&] { e2e.hit(e2e.get_plain_app_close, 200); }});
    // Signed in: cookie session plus the user's row. Compare with app/plain.
    cases.push_back({"e2e_rtt app/signed-in", [&] { e2e.hit(e2e.get_me_app, 200); }});
    // An htmx swap: session, user row, 20 items, HTML fragment, gzip.
    cases.push_back({"e2e_rtt app/htmx items gz", [&] { e2e.hit(e2e.get_items_htmx, 200); }});
    // A native app's request: bearer access token, no database.
    cases.push_back({"e2e_rtt api/bearer", [&] { e2e.hit(e2e.get_api_me, 200); }});

    // SSE fan-out: one event reaches every open stream. Its own server, so the streams' threads
    // do not sit beside the request benchmarks above.
    struct FanoutRig {
        revet_perf::e2e::ServerProc server;
        std::optional<revet_perf::e2e::Fanout> fan;
        int n;
        explicit FanoutRig(int subscribers) : n(subscribers) {}
        void publish() {
            if (!fan) {
                if (!server.start()) {
                    std::println(stderr, "sse: server failed to start");
                    std::exit(1);
                }
                fan.emplace();
                if (!fan->open(server.port(), n)) {
                    std::println(stderr, "sse: could not open {} streams", n);
                    std::exit(1);
                }
            }
            if (!fan->publish()) {
                std::println(stderr, "sse: an event did not arrive");
                std::exit(1);
            }
        }
    };
    static FanoutRig fan_1(1);
    static FanoutRig fan_16(16);
    static FanoutRig fan_128(128);
    cases.push_back({"e2e_sse_fanout 1", [&] { fan_1.publish(); }});
    cases.push_back({"e2e_sse_fanout 16", [&] { fan_16.publish(); }});
    cases.push_back({"e2e_sse_fanout 128", [&] { fan_128.publish(); }});

#ifdef REVET_DB_POSTGRES
    // Postgres over the network. Only when REVET_TEST_PG_URL names a database the benchmark may write to.
    if (const char* pg_url = std::getenv("REVET_TEST_PG_URL"); pg_url != nullptr && *pg_url != '\0') {
        struct Pg {
            std::unique_ptr<db::postgres::Pool> pool;
            explicit Pg(const char* url) : pool(std::make_unique<db::postgres::Pool>(url, 2)) {
                db::postgres::Handle<db::Write> h(*pool);
                h.exec("DROP TABLE IF EXISTS revet_perf_items");
                h.exec("CREATE TABLE revet_perf_items (id BIGINT PRIMARY KEY, name TEXT NOT NULL,"
                       " score DOUBLE PRECISION, active BOOLEAN NOT NULL)");
                for (int i = 0; i < 50; ++i) {
                    h.exec("INSERT INTO revet_perf_items (id, name, score, active) VALUES (?, ?, ?, ?)",
                           std::int64_t{i}, "item-name-value", 12.345 + static_cast<double>(i), i % 2 == 0);
                }
                h.exec("CREATE TABLE IF NOT EXISTS revet_perf_log (id BIGSERIAL PRIMARY KEY, note TEXT NOT NULL)");
            }
        };
        static Pg pg(pg_url);
        cases.push_back(
            {"db_pg_point_lookup", [&] {
                 db::postgres::Handle<db::Read> h(*pg.pool);
                 do_not_optimize(h.query_as<std::int64_t, std::string, double, bool>(
                     "SELECT id, name, score, active FROM revet_perf_items WHERE id = ?", std::int64_t{17}));
             }});
        cases.push_back({"db_pg_select 50-row", [&] {
                             db::postgres::Handle<db::Read> h(*pg.pool);
                             const auto rows = h.query_as<std::int64_t, std::string, double, bool>(
                                 "SELECT id, name, score, active FROM revet_perf_items WHERE id >= ? ORDER BY id",
                                 std::int64_t{0});
                             do_not_optimize(rows.size());
                         }});
        cases.push_back({"db_pg_10_queries_per_req", [&] {
                             db::postgres::Handle<db::Read> h(*pg.pool);
                             for (std::int64_t i = 0; i < 10; ++i) {
                                 do_not_optimize(
                                     h.query_as<std::string>("SELECT name FROM revet_perf_items WHERE id = ?", i));
                             }
                         }});
        cases.push_back({"db_pg_insert_txn 20", [&] {
                             db::postgres::Handle<db::Write> h(*pg.pool);
                             h.exec("BEGIN");
                             for (int i = 0; i < 20; ++i) {
                                 h.exec("INSERT INTO revet_perf_log (note) VALUES (?)", "a note of moderate length");
                             }
                             h.exec("COMMIT");
                         }});
    }
#endif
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

double g_min_delta_pct = 5.0;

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
        // Significant only when the 95% CIs don't overlap AND the change clears the noise floor:
        // within-run CIs ignore between-run drift (frequency, other load), which is often 5%+.
        std::string sig = "~";
        if (c.high_ns < b.low_ns && -delta >= g_min_delta_pct) {
            sig = "✅";
        } else if (c.low_ns > b.high_ns && delta >= g_min_delta_pct) {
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

// Starts a sampling profiler attached to `pid` for `seconds`; returns the profiler's pid.
// macOS: `sample` (text call graph) or `xctrace` (Instruments .trace). Linux: `perf record -g`.
auto spawn_profiler(pid_t pid, int seconds, const std::filesystem::path& out_path, bool use_xctrace) -> pid_t {
    std::error_code ec;
    std::filesystem::create_directories(out_path.parent_path(), ec);
    std::string pid_str = std::to_string(pid);
    std::string sec_str = std::to_string(seconds);
    std::string out_str = out_path.string();

    std::fflush(stdout); // the child must not re-emit our buffered output
    const pid_t profiler = ::fork();
    if (profiler != 0) {
        return profiler;
    }
    // Profiler chatter would interleave with benchmark output.
    if (std::FILE* f = std::freopen("/dev/null", "w", stdout); f == nullptr) {
        _exit(127);
    }
#ifdef __APPLE__
    if (use_xctrace) {
        std::string limit = sec_str + "s";
        std::array<char*, 12> argv = {
            const_cast<char*>("xcrun"),
            const_cast<char*>("xctrace"),
            const_cast<char*>("record"),
            const_cast<char*>("--template"),
            const_cast<char*>("Time Profiler"),
            const_cast<char*>("--attach"),
            pid_str.data(),
            const_cast<char*>("--time-limit"),
            limit.data(),
            const_cast<char*>("--output"),
            out_str.data(),
            nullptr,
        };
        ::execvp("xcrun", argv.data());
    } else {
        // -mayDie: keep going if the target exits; 1 ms interval is the default.
        std::array<char*, 7> argv = {
            const_cast<char*>("sample"), pid_str.data(), sec_str.data(), const_cast<char*>("-mayDie"),
            const_cast<char*>("-f"),     out_str.data(), nullptr,
        };
        ::execvp("sample", argv.data());
    }
#else
    (void)use_xctrace;
    std::array<char*, 13> perf_argv = {
        const_cast<char*>("perf"),
        const_cast<char*>("record"),
        const_cast<char*>("-F"),
        const_cast<char*>("999"),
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

auto wait_profiler(pid_t profiler) -> int {
    int status = 0;
    ::waitpid(profiler, &status, 0);
    return WIFEXITED(status) ? WEXITSTATUS(status) : 1;
}

auto read_file(const std::filesystem::path& p) -> std::optional<std::string> {
    std::ifstream in(p, std::ios::binary);
    if (!in) {
        return std::nullopt;
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

auto write_file(const std::filesystem::path& p, std::string_view data) -> bool {
    std::error_code ec;
    std::filesystem::create_directories(p.parent_path(), ec);
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out << data;
    return static_cast<bool>(out);
}

// Profiler output (sample text / perf.data / perf script / folded) -> folded stacks.
auto fold_any(const std::filesystem::path& in) -> revet_perf::flame::Folded {
    namespace fl = revet_perf::flame;
#ifndef __APPLE__
    if (in.extension() == ".data") {
        const std::string cmd = std::format("perf script -i '{}' 2>/dev/null", in.string());
        std::string text;
        if (std::FILE* p = ::popen(cmd.c_str(), "r"); p != nullptr) {
            std::array<char, 65536> buf{};
            std::size_t n = 0;
            while ((n = std::fread(buf.data(), 1, buf.size(), p)) > 0) {
                text.append(buf.data(), n);
            }
            ::pclose(p);
        }
        return fl::fold_perf_script(text);
    }
#endif
    const auto text = read_file(in);
    if (!text) {
        return {};
    }
    if (text->contains("Call graph:")) {
        return fl::fold_sample(*text);
    }
    auto folded = fl::load_folded(*text);
    if (!folded.empty()) {
        return folded;
    }
    return fl::fold_perf_script(*text);
}

// Folded stacks -> <out>.svg + <out>.folded, and a self-time table on stdout.
bool g_keep_idle = false;

auto emit_flame(const revet_perf::flame::Folded& raw, const std::filesystem::path& svg_out, std::string_view title,
                std::size_t top) -> int {
    namespace fl = revet_perf::flame;
    const auto folded = g_keep_idle ? raw : fl::drop_idle(raw);
    if (folded.empty()) {
        std::println(stderr, "No stacks collected (is the profiler allowed to attach?)");
        return 1;
    }
    auto folded_path = svg_out;
    folded_path.replace_extension(".folded");
    if (!write_file(svg_out, fl::render_flame_svg(folded, title)) ||
        !write_file(folded_path, fl::to_folded_text(folded))) {
        std::println(stderr, "Failed to write {}", svg_out.string());
        return 1;
    }
    const auto [rows, total] = fl::top_frames(folded, top);
    std::println("Flame graph: {}\nFolded:      {}\n", svg_out.string(), folded_path.string());
    std::println("{:>7} {:>7}  {}", "self%", "total%", "frame");
    for (const auto& r : rows) {
        const double sp = 100.0 * static_cast<double>(r.self) / static_cast<double>(std::max<std::uint64_t>(total, 1));
        const double tp = 100.0 * static_cast<double>(r.total) / static_cast<double>(std::max<std::uint64_t>(total, 1));
        std::println("{:>6.2f}% {:>6.2f}%  {}", sp, tp, r.name.size() > 140 ? r.name.substr(0, 140) + ".." : r.name);
    }
    return 0;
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
    // Warm (and, for e2e cases, start the server) before attaching.
    for (const auto* bc : selected) {
        bc->fn();
    }
    const pid_t profiler = spawn_profiler(::getpid(), seconds, out_path, use_xctrace);
    if (profiler < 0) {
        std::println(stderr, "fork() failed");
        return 1;
    }
    const auto deadline = Clock::now() + std::chrono::seconds(seconds) + std::chrono::milliseconds(300);
    std::uint64_t loops = 0;
    while (Clock::now() < deadline) {
        for (const auto* bc : selected) {
            bc->fn();
        }
        ++loops;
    }
    const int rc = wait_profiler(profiler);
    std::println("Profiled {} benchmark(s) ({} loops) -> {}", selected.size(), loops, out_path.string());
    return rc;
}

auto native_profile_path(const std::filesystem::path& dir, std::string_view stem) -> std::filesystem::path {
#ifdef __APPLE__
    return dir / (std::string(stem) + ".sample.txt");
#else
    return dir / (std::string(stem) + ".perf.data");
#endif
}

struct LoadOpts {
    std::string path = "/app/page";
    int conns = 16;
    double seconds = 5;
    bool gzip = true;
    bool post = false;
    bool close = false;
    int server_threads = 0;
    std::string flame_out; // non-empty: profile the server during the run
    std::string save;      // non-empty: save as snapshot for `compare`
};

auto run_load_cmd(const LoadOpts& o, const std::filesystem::path& perf_dir) -> int {
    namespace e = revet_perf::e2e;
    e::ServerProc server;
    if (!server.start(o.server_threads)) {
        std::println(stderr, "server failed to start");
        return 1;
    }
    const auto session = e::make_session(server.port());
    if (!session) {
        std::println(stderr, "could not get CSRF session");
        return 1;
    }
    std::string req = o.post ? e::post_req(o.path, "name=Alice+Smith&email=alice%40example.com&note=hello+world",
                                           session->cookie, session->token)
                             : e::get_req(o.path, o.gzip, session->cookie);
    if (o.close) {
        req.replace(req.find("keep-alive"), 10, "close");
    }
    {
        e::Client probe(server.port());
        const int st = probe.roundtrip(req);
        if (st < 200 || st >= 400) {
            std::println(stderr, "{} {} -> HTTP {}", o.post ? "POST" : "GET", o.path, st);
            return 1;
        }
        std::println("{} {}  ({} B body{}), {} conns, {:.0f}s, server pid {}", o.post ? "POST" : "GET", o.path,
                     probe.last_body().size(), probe.last_header("content-encoding") == "gzip" ? ", gzip" : "", o.conns,
                     o.seconds, server.pid());
    }
    if (o.close) {
        std::println("  note: --close leaves a TIME_WAIT socket per request; loopback has ~16k ephemeral ports,\n"
                     "        so keep runs short (rate x seconds < ~10k) and space them ~30s apart.");
    }
    // Warmup
    (void)e::run_load(server.port(), req, o.conns, o.close ? 0.1 : 0.5);

    pid_t profiler = -1;
    const auto raw_path = native_profile_path(perf_dir, "load");
    if (!o.flame_out.empty()) {
        profiler = spawn_profiler(server.pid(), static_cast<int>(o.seconds), raw_path, false);
    }
    const auto r = e::run_load(server.port(), req, o.conns, o.seconds);
    std::println("  {:>10.0f} req/s   ok {}  err {}", r.rps, r.ok, r.errors);
    std::println("  latency us: mean {:.1f}  p50 {:.1f}  p90 {:.1f}  p99 {:.1f}  p99.9 {:.1f}  max {:.1f}", r.mean_us,
                 r.p50_us, r.p90_us, r.p99_us, r.p999_us, r.max_us);
    int rc = 0;
    if (profiler > 0) {
        (void)wait_profiler(profiler);
        rc = emit_flame(fold_any(raw_path), o.flame_out,
                        std::format("revet server: {} {} c={}", o.post ? "POST" : "GET", o.path, o.conns), 30);
    }
    if (!o.save.empty()) {
        const std::string tag = std::format("{} {} c={}", o.post ? "POST" : "GET", o.path, o.conns);
        auto stat = [&](std::string n, double ns) -> Stats {
            return Stats{
                .name = std::move(n), .mean_ns = ns, .median_ns = ns, .low_ns = ns, .high_ns = ns, .samples = 1};
        };
        std::vector<Stats> st{stat("load ns/req " + tag, 1e9 / std::max(r.rps, 1.0)),
                              stat("load p50 " + tag, r.p50_us * 1000), stat("load p99 " + tag, r.p99_us * 1000)};
        const auto p = perf_dir / (o.save + ".json");
        // Merge into an existing snapshot so several load runs can share one name.
        if (auto prev = load_snapshot(p)) {
            for (auto& s : *prev) {
                if (std::ranges::none_of(st, [&](const Stats& n) { return n.name == s.name; })) {
                    st.push_back(std::move(s));
                }
            }
        }
        (void)save_snapshot(p, o.save, st);
        std::println("Saved {}", p.string());
    }
    server.stop();
    return rc;
}

void print_usage() {
    std::println(
        "Usage:\n"
        "  revet_perf list\n"
        "  revet_perf save <name> [--filter <substr>] [--samples N] [--dir <path>]\n"
        "  revet_perf compare <base> <cand> [--dir <path>] [--min-delta PCT (default 5)]\n"
        "  revet_perf run <base> [--name <cand>] [--filter <substr>] [--samples N] [--dir <path>]\n"
        "  revet_perf profile <filter> [--seconds N] [--out <path>] [--xctrace]\n"
        "  revet_perf flame <filter> [--seconds N] [--out <file.svg>] [--top N]   bench -> flame graph\n"
        "  revet_perf flame --pid <pid> [--seconds N] [--out <file.svg>]        any running process (a Revet app)\n"
        "  revet_perf fold <sample.txt|perf.data|perf-script.txt|x.folded> [--out <file.svg>]\n"
        "    (flame/fold/load --flame drop idle thread waits; --idle keeps them)\n"
        "  revet_perf load [--path /app/page] [--conns N] [--seconds S] [--no-gzip] [--post] [--close]\n"
        "                  [--server-threads N] [--flame <file.svg>] [--save <name>]\n"
        "\n"
        "e2e_* benchmarks and `load` run a real web::listen() server in a child process on loopback.\n"
        "Routes: /bare/{{plain,page,json,users/:id/posts/:pid,form}} (no middleware) and the same under /app\n"
        "with security + CSRF middleware.");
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
    std::size_t top = 30;
    pid_t attach_pid = -1;
    LoadOpts lo;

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
        } else if (a == "--min-delta" && i + 1 < args.size()) {
            g_min_delta_pct = std::stod(args[++i]);
        } else if (a == "--idle") {
            g_keep_idle = true;
        } else if (a == "--top" && i + 1 < args.size()) {
            top = std::stoull(args[++i]);
        } else if (a == "--pid" && i + 1 < args.size()) {
            attach_pid = static_cast<pid_t>(std::stoi(args[++i]));
        } else if (a == "--path" && i + 1 < args.size()) {
            lo.path = args[++i];
        } else if (a == "--conns" && i + 1 < args.size()) {
            lo.conns = std::max(1, std::stoi(args[++i]));
        } else if (a == "--no-gzip") {
            lo.gzip = false;
        } else if (a == "--post") {
            lo.post = true;
        } else if (a == "--close") {
            lo.close = true;
        } else if (a == "--server-threads" && i + 1 < args.size()) {
            lo.server_threads = std::stoi(args[++i]);
        } else if (a == "--flame" && i + 1 < args.size()) {
            lo.flame_out = args[++i];
        } else if (a == "--save" && i + 1 < args.size()) {
            lo.save = args[++i];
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

    if (cmd == "fold") {
        if (pos.empty()) {
            print_usage();
            return 1;
        }
        const std::filesystem::path in(pos[0]);
        auto out = profile_out.empty() ? std::filesystem::path(in).replace_extension(".svg") : profile_out;
        return emit_flame(fold_any(in), out, in.filename().string(), top);
    }

    if (cmd == "load") {
        lo.seconds = seconds;
        if (lo.post && lo.path == "/app/page") {
            lo.path = "/app/form";
        }
        return run_load_cmd(lo, perf_dir);
    }

    if (cmd == "flame" && attach_pid > 0) {
        const auto raw = native_profile_path(perf_dir, std::format("pid{}", attach_pid));
        const pid_t prof = spawn_profiler(attach_pid, seconds, raw, false);
        if (prof < 0 || wait_profiler(prof) != 0) {
            std::println(stderr, "profiler failed");
            return 1;
        }
        const auto out = profile_out.empty() ? perf_dir / std::format("pid{}.svg", attach_pid) : profile_out;
        return emit_flame(fold_any(raw), out, std::format("pid {} ({}s)", attach_pid, seconds), top);
    }

    Fixtures fx;
    const auto suite = build_suite(fx);

    if (cmd == "flame") {
        const std::string_view ffilter = pos.empty() ? std::string_view(filter) : pos[0];
        const auto raw = native_profile_path(perf_dir, "flame");
        if (const int rc = run_profile(suite, ffilter, seconds, raw, false); rc != 0) {
            return rc;
        }
        std::string stem(ffilter.empty() ? "all" : ffilter);
        std::ranges::replace_if(stem, [](char c) { return c == ' ' || c == '/'; }, '_');
        const auto out = profile_out.empty() ? perf_dir / ("flame-" + stem + ".svg") : profile_out;
        return emit_flame(fold_any(raw), out, std::format("revet_perf: {}", ffilter.empty() ? "all" : ffilter), top);
    }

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
