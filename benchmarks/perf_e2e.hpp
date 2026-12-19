#pragma once
// End-to-end HTTP benchmarks for revet_perf: a real web::listen() server in a forked child process,
// driven over loopback by a C++ keep-alive load generator. The server runs in its own process so
// `sample`/`perf` can profile the server alone (no client frames in the flame graph).
//
// Routes (same handler code under two pipelines):
//   /bare/...  no middleware: raw framework cost (parse, route, dispatch, serialize, send)
//   /app/...   security::middleware + csrf::middleware guards, like the app template

#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <format>
#include <memory>
#include <mutex>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <optional>
#include <print>
#include <revet/auth/tokens.hpp>
#include <revet/crypto.hpp>
#include <revet/csrf.hpp>
#include <revet/db/sqlite.hpp>
#include <revet/html.hpp>
#include <revet/htmx.hpp>
#include <revet/json_write.hpp>
#include <revet/sanitize.hpp>
#include <revet/security.hpp>
#include <revet/web.hpp>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace revet_perf::e2e {

// ── Server side ────────────────────────────────────────────────────────────────

inline auto page_body() -> html::Node {
    std::string rows;
    rows.reserve(12288);
    for (int i = 0; i < 50; ++i) {
        rows += html::tr(" .row", html::td(" .num", i),
                         html::td(" .name", html::a(html::attr.href(std::format("/users/{}", i)), "Alice & Bob <dev>")),
                         html::td(" .role", "Engineer"), html::td(" .status", html::span(" .ok", "Active")))
                    .str;
    }
    return html::table(" .data-table",
                       html::thead(html::tr(html::th("ID"), html::th("Name"), html::th("Role"), html::th("Status"))),
                       html::tbody(html::raw(std::move(rows))));
}

inline auto full_page(const web::Request& req) -> web::Response {
    auto head = html::standard_head({
        .title = "Dashboard — Revet",
        .description = "Fast C++23 web framework",
        .theme_color = "#111827",
        .icon = "/favicon.svg",
        .theme_restore = true,
        .htmx = true,
        .optimistic = true,
        .nonce = std::string(web::security::current_nonce()),
    });
    return web::to_response(
        html::html_doc{html::lang("en"), std::move(head),
                       html::body{web::csrf::htmx_headers(req), html::main_el{html::h1{"Users"}, page_body()}}});
}

inline auto json_body() -> web::Response {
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
    web::Response r;
    r.body = w.str();
    r.content_type = "application/json";
    return r;
}

inline auto plain() -> web::Response {
    web::Response r;
    r.body = "Hello, World!";
    r.content_type = "text/plain; charset=utf-8";
    return r;
}

// ── A small signed-in app: users and their items in SQLite, a cookie session, an API token ──
//
// The session cookie is built the way generated [[revet::state]] code builds one: the user id packed,
// base64, then sealed with REVET_COOKIE_KEY.

inline constexpr std::string_view k_session_cookie = "_cw_Session";
inline constexpr int k_users = 10;
inline constexpr int k_items_per_user = 40;

inline auto app_db() -> std::unique_ptr<db::sqlite::Pool>& {
    static std::unique_ptr<db::sqlite::Pool> pool;
    return pool;
}

// Runs in the server process before listen().
inline auto app_db_path(pid_t pid) -> std::filesystem::path {
    return std::filesystem::temp_directory_path() / std::format("revet_perf_e2e_{}.db", pid);
}

inline void init_app_db() {
    const auto path = app_db_path(::getpid());
    std::error_code ec;
    std::filesystem::remove(path, ec);
    app_db() = std::make_unique<db::sqlite::Pool>(path.string(), 4);
    db::sqlite::Handle<db::Write> h(*app_db());
    h.exec("CREATE TABLE users (id TEXT PRIMARY KEY, name TEXT NOT NULL, email TEXT NOT NULL)");
    h.exec("CREATE TABLE items (id INTEGER PRIMARY KEY, user_id TEXT NOT NULL, title TEXT NOT NULL,"
           " done INTEGER NOT NULL, updated_at INTEGER NOT NULL)");
    h.exec("CREATE INDEX items_user_updated ON items (user_id, updated_at DESC)");
    h.exec("BEGIN");
    for (int u = 0; u < k_users; ++u) {
        h.exec("INSERT INTO users (id, name, email) VALUES (?, ?, ?)", std::format("user-{}", u),
               std::format("User {} <O'Brien & Co>", u), std::format("user{}@example.com", u));
        for (int i = 0; i < k_items_per_user; ++i) {
            h.exec("INSERT INTO items (user_id, title, done, updated_at) VALUES (?, ?, ?, ?)",
                   std::format("user-{}", u),
                   std::format("Item {} for user {}: call back about the <quote> & invoice", i, u), i % 3 == 0 ? 1 : 0,
                   1'700'000'000LL + (i * 37));
        }
    }
    h.exec("COMMIT");
}

inline auto seal_session(std::string_view user_id) -> std::string {
    std::string packed;
    const auto len = static_cast<std::uint32_t>(user_id.size());
    packed.append(reinterpret_cast<const char*>(&len), 4); // NOLINT(cppcoreguidelines-pro-type-reinterpret-cast)
    packed.append(user_id);
    return web::crypto::encrypt(sanitize::base64_encode(packed));
}

// The signed-in user's id from the session cookie, or nothing.
inline auto session_user(const web::Request& req) -> std::optional<std::string> {
    const std::string_view sealed = req.cookies.get_view(k_session_cookie);
    if (sealed.empty()) {
        return std::nullopt;
    }
    const std::string raw = sanitize::base64_decode(web::crypto::decrypt(sealed));
    std::uint32_t len = 0;
    if (raw.size() < 4) {
        return std::nullopt;
    }
    std::memcpy(&len, raw.data(), 4);
    if (len == 0 || raw.size() - 4 < len) {
        return std::nullopt;
    }
    return raw.substr(4, len);
}

struct User {
    std::string id;
    std::string name;
    std::string email;
};

// Cookie, then the user's row: what a signed-in page does before its own work.
inline auto signed_in(const web::Request& req) -> std::optional<User> {
    auto id = session_user(req);
    if (!id) {
        return std::nullopt;
    }
    const db::sqlite::Handle<db::Read> h(*app_db());
    auto rows = h.query_as<std::string, std::string>("SELECT name, email FROM users WHERE id = ?", *id);
    if (rows.empty()) {
        return std::nullopt;
    }
    auto& [name, email] = rows.front();
    return User{.id = std::move(*id), .name = std::move(name), .email = std::move(email)};
}

inline auto unauthorized() -> web::Response {
    return web::Response{.body = "sign in", .status = web::status::unauthorized};
}

// GET /app/me: signed-in, tiny body. Compare with /app/plain for the cost of the session.
inline auto me_page(const web::Request& req) -> web::Response {
    const auto u = signed_in(req);
    if (!u) {
        return unauthorized();
    }
    return web::to_response(html::p(" .who", "Signed in as ", u->name));
}

// GET /app/items with HX-Request: the list section an htmx swap replaces. Session, user row,
// 20 newest items, HTML fragment, gzip.
inline auto items_partial(const web::Request& req) -> web::Response {
    const auto u = signed_in(req);
    if (!u) {
        return unauthorized();
    }
    const db::sqlite::Handle<db::Read> h(*app_db());
    const auto rows = h.query_as<std::int64_t, std::string, std::int64_t, std::int64_t>(
        "SELECT id, title, done, updated_at FROM items WHERE user_id = ? ORDER BY updated_at DESC LIMIT 20", u->id);
    std::string lis;
    lis.reserve(8192);
    for (const auto& [id, title, done, updated] : rows) {
        lis += html::li(html::attr.id(std::format("item-{}", id)), done != 0 ? " .item.done" : " .item",
                        html::input(html::attr.type("checkbox"), html::attr.name("done"),
                                    htmx::attr::post(std::format("/app/items/{}/toggle", id)),
                                    htmx::attr::target(std::format("#item-{}", id)), htmx::attr::swap_outer_html()),
                        html::span(" .title", title), html::time_el(" .ago", std::to_string(updated)))
                   .str;
    }
    return web::to_response(html::ul(html::attr.id("items"), " .items", html::raw(std::move(lis))));
}

// SSE fan-out: GET /bare/notify publishes one event; every open /bare/live stream sends it.
struct Live {
    std::mutex mu;
    std::condition_variable cv;
    std::uint64_t gen = 0;
    std::string msg;
};

inline auto live() -> Live& {
    static Live l;
    return l;
}

inline void live_stream(const web::Request& /*req*/, web::SSEWriter& w) {
    auto& l = live();
    std::uint64_t seen = 0;
    {
        const std::scoped_lock lock(l.mu);
        seen = l.gen;
    }
    while (true) {
        std::string msg;
        {
            std::unique_lock lock(l.mu);
            if (!l.cv.wait_for(lock, std::chrono::seconds(1), [&] { return l.gen != seen; })) {
                lock.unlock();
                if (!w.alive()) {
                    return;
                }
                continue;
            }
            seen = l.gen;
            msg = l.msg;
        }
        w.send(msg, "update", std::to_string(seen));
    }
}

inline auto live_notify() -> web::Response {
    // The fragment an htmx sse-swap would put in place.
    auto frag = html::div(html::attr.id("count"), " .badge", html::span("3 new"), html::span(" .ago", "just now")).str;
    auto& l = live();
    {
        const std::scoped_lock lock(l.mu);
        ++l.gen;
        l.msg = std::move(frag);
    }
    l.cv.notify_all();
    return plain();
}

inline auto make_routes() -> std::vector<web::Route> {
    const std::vector<web::Middleware> app_guards{web::security::middleware(), web::csrf::middleware};
    std::vector<web::Route> routes;
    auto add = [&](std::string path, web::Handler get, web::Handler post, bool app) -> void {
        web::Route r;
        r.path = std::move(path);
        r.get = std::move(get);
        r.post = std::move(post);
        if (app) {
            r.guards = app_guards;
        }
        routes.push_back(std::move(r));
    };
    for (const bool app : {false, true}) {
        const std::string p = app ? "/app" : "/bare";
        add(p + "/plain", [](const web::Request&) -> web::Response { return plain(); }, {}, app);
        add(p + "/page", [](const web::Request& req) -> web::Response { return full_page(req); }, {}, app);
        add(p + "/json", [](const web::Request&) -> web::Response { return json_body(); }, {}, app);
        add(
            p + "/users/:id/posts/:pid",
            [](const web::Request& req) -> web::Response {
                return web::to_response(
                    html::div(" .post", html::h2(req.params.get("id")), html::p(req.params.get("pid"))));
            },
            {}, app);
        add(
            p + "/token",
            [](const web::Request& req) -> web::Response { return web::to_response(web::csrf::token_from(req)); }, {},
            app);
        add(
            p + "/form", {},
            [](const web::Request& req) -> web::Response {
                return web::to_response(html::p("Saved ", req.form.get("name"), " / ", req.form.get("email")));
            },
            app);
    }
    add(
        "/app/signin", [](const web::Request&) -> web::Response { return web::to_response(seal_session("user-3")); },
        {}, true);
    add("/app/me", [](const web::Request& req) -> web::Response { return me_page(req); }, {}, true);
    add("/app/items", [](const web::Request& req) -> web::Response { return items_partial(req); }, {}, true);
    add(
        "/api/token",
        [](const web::Request&) -> web::Response {
            return web::to_response(web::auth::tokens::detail::make_access_token(
                {.user_id = "user-3", .session_id = "0123456789abcdef0123456789abcdef"},
                web::auth::tokens::detail::unix_now() + 3600));
        },
        {}, false);
    {
        web::Route r;
        r.path = "/api/me";
        r.get = [](const web::Request&) -> web::Response {
            const auto& p = web::api::principal<web::auth::tokens::Principal>();
            return web::Response{.body = std::format(R"({{"user":"{}"}})", p.user_id),
                                 .content_type = "application/json"};
        };
        r.guards = {web::auth::tokens::guard()};
        routes.push_back(std::move(r));
    }
    {
        web::Route r;
        r.path = "/bare/live";
        r.sse = live_stream;
        routes.push_back(std::move(r));
    }
    add("/bare/notify", [](const web::Request&) -> web::Response { return live_notify(); }, {}, false);
    // Filler routes so matching is not trivially cheap (typical app has 20-60).
    for (int i = 0; i < 40; ++i) {
        add(
            std::format("/filler/{}/:id/detail", i), [](const web::Request&) -> web::Response { return plain(); }, {},
            false);
    }
    return routes;
}

class ServerProc {
public:
    ServerProc() = default;
    ServerProc(const ServerProc&) = delete;
    auto operator=(const ServerProc&) -> ServerProc& = delete;
    ServerProc(ServerProc&&) = delete;
    auto operator=(ServerProc&&) -> ServerProc& = delete;
    ~ServerProc() {
        stop();
    }

    auto start(int request_threads = 0) -> bool {
        port_ = free_port();
        if (port_ <= 0) {
            return false;
        }
        const pid_t parent = ::getpid();
        std::fflush(stdout);
        pid_ = ::fork();
        if (pid_ < 0) {
            return false;
        }
        if (pid_ == 0) {
            // Exit if the benchmark process dies so no orphan server keeps the port.
            std::thread([parent] -> void {
                while (::getppid() == parent) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(200));
                }
                _exit(0);
            }).detach();
            auto& cfg = web::detail::server_config();
            cfg.port = port_;
            cfg.binds = {"127.0.0.1"};
            cfg.request_threads = request_threads;
            init_app_db();
            static const auto routes = make_routes();
            ::setenv("REVET_LOG_LEVEL", "error", 1);
            ::setenv("REVET_COOKIE_KEY", "4f1c9a0e5b7d3c2a8e6f0b1d9c7a5e3f2b4d6c8a0e1f3b5d7c9a2e4f6b8d0c1a", 0);
            std::FILE* devnull = std::freopen("/dev/null", "w", stdout);
            (void)devnull;
            try {
                web::listen(routes);
            } catch (...) {
            }
            _exit(1);
        }
        // Wait until it accepts.
        for (int i = 0; i < 500; ++i) {
            if (const int fd = connect_fd(port_); fd >= 0) {
                ::close(fd);
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        stop();
        return false;
    }

    void stop() {
        if (pid_ > 0) {
            ::kill(pid_, SIGKILL);
            int st = 0;
            ::waitpid(pid_, &st, 0);
            for (const char* ext : {"", "-wal", "-shm"}) {
                std::error_code ec;
                std::filesystem::remove(app_db_path(pid_).string() + ext, ec);
            }
            pid_ = -1;
        }
    }

    [[nodiscard]] auto port() const noexcept -> int {
        return port_;
    }
    [[nodiscard]] auto pid() const noexcept -> pid_t {
        return pid_;
    }

    static auto connect_fd(int port) -> int {
        const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) {
            return -1;
        }
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = htons(static_cast<std::uint16_t>(port));
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
        if (::connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0) {
            ::close(fd);
            return -1;
        }
        const int one = 1;
        (void)::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        return fd;
    }

private:
    static auto free_port() -> int {
        const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = 0;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t len = sizeof(a);
        // NOLINTBEGIN(cppcoreguidelines-pro-type-reinterpret-cast)
        if (::bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0 ||
            ::getsockname(fd, reinterpret_cast<sockaddr*>(&a), &len) != 0) {
            ::close(fd);
            return -1;
        }
        // NOLINTEND(cppcoreguidelines-pro-type-reinterpret-cast)
        ::close(fd);
        return ntohs(a.sin_port);
    }

    int port_ = 0;
    pid_t pid_ = -1;
};

// ── Client side ────────────────────────────────────────────────────────────────

// One keep-alive HTTP/1.1 connection. Reconnects when the server closes.
class Client {
public:
    explicit Client(int port) : port_(port) {}
    Client(const Client&) = delete;
    auto operator=(const Client&) -> Client& = delete;
    Client(Client&& o) noexcept : port_(o.port_), fd_(std::exchange(o.fd_, -1)), buf_(std::move(o.buf_)) {}
    auto operator=(Client&&) -> Client& = delete;
    ~Client() {
        if (fd_ >= 0) {
            ::close(fd_);
        }
    }

    // Sends `req` and reads one full response. Returns HTTP status or -1.
    auto roundtrip(std::string_view req) -> int {
        for (int attempt = 0; attempt < 2; ++attempt) {
            if (fd_ < 0) {
                fd_ = ServerProc::connect_fd(port_);
                if (fd_ < 0) {
                    return -1;
                }
                buf_.clear();
            }
            if (!send_all(req)) {
                reset();
                continue;
            }
            const int st = read_response();
            if (st > 0) {
                return st;
            }
            reset();
        }
        return -1;
    }

    void reset() {
        if (fd_ >= 0) {
            ::close(fd_);
            fd_ = -1;
        }
        buf_.clear();
    }

    [[nodiscard]] auto last_body() const -> std::string_view {
        return body_;
    }
    [[nodiscard]] auto last_header(std::string_view lower_name) const -> std::string_view {
        return find_header(head_, lower_name);
    }

private:
    auto send_all(std::string_view d) const -> bool {
        while (!d.empty()) {
            const ssize_t n = ::send(fd_, d.data(), d.size(), 0);
            if (n < 0 && errno == EINTR) {
                continue;
            }
            if (n <= 0) {
                return false;
            }
            d.remove_prefix(static_cast<std::size_t>(n));
        }
        return true;
    }

    auto fill() -> bool {
        std::array<char, 16384> tmp{};
        while (true) {
            const ssize_t n = ::recv(fd_, tmp.data(), tmp.size(), 0);
            if (n < 0 && errno == EINTR) {
                continue;
            }
            if (n <= 0) {
                return false;
            }
            buf_.append(tmp.data(), static_cast<std::size_t>(n));
            return true;
        }
    }

    static auto find_header(std::string_view head, std::string_view lower_name) -> std::string_view {
        std::size_t pos = head.find("\r\n");
        while (pos != std::string_view::npos && pos + 2 < head.size()) {
            const std::size_t s = pos + 2;
            const std::size_t e = head.find("\r\n", s);
            const std::string_view line = head.substr(s, e == std::string_view::npos ? std::string_view::npos : e - s);
            const std::size_t colon = line.find(':');
            if (colon == lower_name.size()) {
                bool eq = true;
                for (std::size_t i = 0; i < colon; ++i) {
                    if (static_cast<char>(std::tolower(static_cast<unsigned char>(line[i]))) != lower_name[i]) {
                        eq = false;
                        break;
                    }
                }
                if (eq) {
                    std::string_view v = line.substr(colon + 1);
                    while (!v.empty() && v.front() == ' ') {
                        v.remove_prefix(1);
                    }
                    return v;
                }
            }
            pos = e;
        }
        return {};
    }

    auto read_response() -> int {
        std::size_t he = std::string::npos;
        while ((he = buf_.find("\r\n\r\n")) == std::string::npos) {
            if (!fill()) {
                return -1;
            }
        }
        head_.assign(buf_, 0, he);
        int status = 0;
        if (head_.size() > 12) {
            std::from_chars(head_.data() + 9, head_.data() + 12, status);
        }
        std::size_t clen = 0;
        const auto cl = find_header(head_, "content-length");
        std::from_chars(cl.data(), cl.data() + cl.size(), clen);
        const bool close_after = find_header(head_, "connection") == "close";
        const std::size_t total = he + 4 + clen;
        while (buf_.size() < total) {
            if (!fill()) {
                return -1;
            }
        }
        body_.assign(buf_, he + 4, clen);
        buf_.erase(0, total);
        if (close_after) {
            reset();
        }
        return status;
    }

    int port_;
    int fd_ = -1;
    std::string buf_;
    std::string head_;
    std::string body_;
};

inline auto get_req(std::string_view path, bool gzip = false, std::string_view cookie = {}) -> std::string {
    std::string r =
        std::format("GET {} HTTP/1.1\r\nHost: 127.0.0.1\r\nUser-Agent: revet_perf/1.0\r\n"
                    "Accept: text/html,application/xhtml+xml,*/*;q=0.8\r\nAccept-Language: en-US,en;q=0.9\r\n",
                    path);
    if (gzip) {
        r += "Accept-Encoding: gzip, deflate, br\r\n";
    }
    if (!cookie.empty()) {
        r += std::format("Cookie: {}\r\n", cookie);
    }
    r += "Connection: keep-alive\r\n\r\n";
    return r;
}

// An htmx GET: what the browser sends when a swap fetches a section.
inline auto htmx_get_req(std::string_view path, std::string_view cookie, std::string_view target) -> std::string {
    return std::format("GET {} HTTP/1.1\r\nHost: 127.0.0.1\r\nUser-Agent: revet_perf/1.0\r\nAccept: */*\r\n"
                       "Accept-Encoding: gzip, deflate, br\r\nHX-Request: true\r\nHX-Target: {}\r\n"
                       "HX-Current-URL: http://127.0.0.1/app\r\nCookie: {}\r\nConnection: keep-alive\r\n\r\n",
                       path, target, cookie);
}

inline auto bearer_get_req(std::string_view path, std::string_view token) -> std::string {
    return std::format(
        "GET {} HTTP/1.1\r\nHost: 127.0.0.1\r\nUser-Agent: revet_perf/1.0\r\nAccept: application/json\r\n"
        "Authorization: Bearer {}\r\nConnection: keep-alive\r\n\r\n",
        path, token);
}

inline auto post_req(std::string_view path, std::string_view body, std::string_view cookie, std::string_view token)
    -> std::string {
    return std::format("POST {} HTTP/1.1\r\nHost: 127.0.0.1\r\nUser-Agent: revet_perf/1.0\r\n"
                       "Content-Type: application/x-www-form-urlencoded\r\nContent-Length: {}\r\n"
                       "Cookie: {}\r\nX-CSRF-Token: {}\r\nConnection: keep-alive\r\n\r\n{}",
                       path, body.size(), cookie, token, body);
}

// A browser-like session: the CSRF cookie and token from one GET, for POSTs and cookie-carrying GETs.
struct Session {
    std::string cookie; // "_csrf=..."
    std::string token;
};

inline auto make_session(int port) -> std::optional<Session> {
    Client c(port);
    if (c.roundtrip(get_req("/app/token")) != 200) {
        return std::nullopt;
    }
    Session s;
    s.token = std::string(c.last_body());
    std::string_view sc = c.last_header("set-cookie");
    sc = sc.substr(0, sc.find(';'));
    if (sc.empty()) {
        return std::nullopt;
    }
    s.cookie = std::string(sc);
    return s;
}

// ── SSE fan-out client ─────────────────────────────────────────────────────────
// `n` open /bare/live streams. publish() sends one notify and returns once every stream has the event.
class Fanout {
public:
    Fanout() = default;
    Fanout(const Fanout&) = delete;
    auto operator=(const Fanout&) -> Fanout& = delete;
    Fanout(Fanout&&) = delete;
    auto operator=(Fanout&&) -> Fanout& = delete;
    ~Fanout() {
        for (const auto& s : subs_) {
            ::close(s.fd);
        }
    }
    auto open(int port, int n) -> bool {
        for (int i = 0; i < n; ++i) {
            Sub s{.fd = ServerProc::connect_fd(port)};
            if (s.fd < 0) {
                return false;
            }
            constexpr std::string_view req =
                "GET /bare/live HTTP/1.1\r\nHost: 127.0.0.1\r\nAccept: text/event-stream\r\n"
                "Cache-Control: no-cache\r\nConnection: keep-alive\r\n\r\n";
            if (::send(s.fd, req.data(), req.size(), 0) != static_cast<ssize_t>(req.size())) {
                ::close(s.fd);
                return false;
            }
            subs_.push_back(std::move(s));
        }
        for (auto& s : subs_) {
            if (!read_until(s, "\r\n\r\n", "HTTP/1.1 200")) {
                return false;
            }
        }
        // Each stream must be waiting before the first event.
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        notify_ = std::make_unique<Client>(port);
        return true;
    }
    [[nodiscard]] auto publish() -> bool {
        if (notify_->roundtrip(get_req("/bare/notify")) != 200) {
            return false;
        }
        return std::ranges::all_of(subs_, [](Sub& s) { return read_until(s, "\n\n"); });
    }

private:
    struct Sub {
        int fd = -1;
        std::string buf;
    };
    // Reads until `end` is in the buffer, then drops through it.
    static auto read_until(Sub& s, std::string_view end, std::string_view must_start = {}) -> bool {
        std::array<char, 4096> tmp{};
        while (true) {
            if (const auto at = s.buf.find(end); at != std::string::npos) {
                const bool ok = s.buf.starts_with(must_start);
                s.buf.erase(0, at + end.size());
                return ok;
            }
            const ssize_t n = ::recv(s.fd, tmp.data(), tmp.size(), 0);
            if (n < 0 && errno == EINTR) {
                continue;
            }
            if (n <= 0) {
                return false;
            }
            s.buf.append(tmp.data(), static_cast<std::size_t>(n));
        }
    }
    std::vector<Sub> subs_;
    std::unique_ptr<Client> notify_;
};

// ── Load generator ─────────────────────────────────────────────────────────────

struct LoadResult {
    std::uint64_t ok = 0;
    std::uint64_t errors = 0;
    double seconds = 0;
    double rps = 0;
    double mean_us = 0;
    double p50_us = 0;
    double p90_us = 0;
    double p99_us = 0;
    double p999_us = 0;
    double max_us = 0;
};

// Closed-loop: `conns` keep-alive connections, one blocking client thread each; every thread sends its
// next request as soon as the previous response arrives.
inline auto run_load(int port, const std::string& request, int conns, double seconds) -> LoadResult {
    conns = std::max(1, conns);
    std::atomic<bool> go{false};
    std::atomic<bool> stop{false};
    std::vector<std::vector<std::uint32_t>> lat(static_cast<std::size_t>(conns)); // units of 100 ns
    std::vector<std::uint64_t> errs(static_cast<std::size_t>(conns), 0);
    std::vector<std::thread> pool;
    pool.reserve(static_cast<std::size_t>(conns));
    for (int t = 0; t < conns; ++t) {
        pool.emplace_back([&, t] -> void {
            Client c(port);
            auto& l = lat[static_cast<std::size_t>(t)];
            l.reserve(1 << 18);
            while (!go.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            while (!stop.load(std::memory_order_relaxed)) {
                const auto s = std::chrono::steady_clock::now();
                const int st = c.roundtrip(request);
                const auto e = std::chrono::steady_clock::now();
                if (st >= 200 && st < 400) {
                    l.push_back(static_cast<std::uint32_t>(
                        std::chrono::duration_cast<std::chrono::nanoseconds>(e - s).count() / 100));
                } else {
                    ++errs[static_cast<std::size_t>(t)];
                }
            }
        });
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    const auto t0 = std::chrono::steady_clock::now();
    go.store(true, std::memory_order_release);
    std::this_thread::sleep_for(std::chrono::duration<double>(seconds));
    stop.store(true);
    for (auto& th : pool) {
        th.join();
    }
    const double el = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();

    std::vector<std::uint32_t> all;
    for (auto& l : lat) {
        all.insert(all.end(), l.begin(), l.end());
    }
    LoadResult r;
    for (const auto e : errs) {
        r.errors += e;
    }
    r.ok = all.size();
    r.seconds = el;
    r.rps = static_cast<double>(r.ok) / el;
    if (!all.empty()) {
        std::ranges::sort(all);
        double sum = 0;
        for (const auto v : all) {
            sum += v;
        }
        auto pct = [&](double p) -> double {
            const auto i = std::min(all.size() - 1, static_cast<std::size_t>(p * static_cast<double>(all.size())));
            return all[i] / 10.0;
        };
        r.mean_us = sum / static_cast<double>(all.size()) / 10.0;
        r.p50_us = pct(0.50);
        r.p90_us = pct(0.90);
        r.p99_us = pct(0.99);
        r.p999_us = pct(0.999);
        r.max_us = all.back() / 10.0;
    }
    return r;
}

} // namespace revet_perf::e2e
