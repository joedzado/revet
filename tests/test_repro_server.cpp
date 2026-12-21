// Server bugs that were found by reading the code: one test each, written before the fix and failing without it.
#include <algorithm>
#include <array>
#include <atomic>
#include <barrier>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <csignal>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <revet/csrf.hpp>
#include <revet/upload.hpp>
#include <revet/web.hpp>
#include <set>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <sys/time.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {
namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;
using std::chrono::milliseconds;

struct Pair {
    int server = -1;
    int client = -1;
    Pair() {
        std::array<int, 2> fds{};
        REQUIRE(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds.data()) == 0);
        server = fds[0];
        client = fds[1];
        (void)std::signal(SIGPIPE, SIG_IGN);
    }
    ~Pair() {
        ::close(client);
    }
    Pair(const Pair&) = delete;
    auto operator=(const Pair&) -> Pair& = delete;
    Pair(Pair&&) = delete;
    auto operator=(Pair&&) -> Pair& = delete;
};

void send_raw(int fd, std::string_view bytes) {
    REQUIRE(std::cmp_equal(::send(fd, bytes.data(), bytes.size(), 0), bytes.size()));
}

void timeout_ms(int fd, int option, int ms) {
    const timeval tv{.tv_sec = ms / 1000, .tv_usec = (ms % 1000) * 1000};
    REQUIRE(::setsockopt(fd, SOL_SOCKET, option, &tv, sizeof(tv)) == 0);
}

auto drain(int fd) -> std::string {
    std::string out;
    std::array<char, 4096> buf{};
    for (ssize_t n = 0; (n = ::recv(fd, buf.data(), buf.size(), MSG_DONTWAIT)) > 0;) {
        out.append(buf.data(), static_cast<std::size_t>(n));
    }
    return out;
}

struct TempDir {
    fs::path path;
    TempDir() {
        auto tmpl = (fs::temp_directory_path() / "revet_repro_XXXXXX").string();
        REQUIRE(::mkdtemp(tmpl.data()) != nullptr);
        path = fs::canonical(tmpl);
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
    TempDir(const TempDir&) = delete;
    auto operator=(const TempDir&) -> TempDir& = delete;
    TempDir(TempDir&&) = delete;
    auto operator=(TempDir&&) -> TempDir& = delete;
};

// Runs one file through uploads::allow, as a request that uploaded it would; returns where it was stored.
auto store(const web::Middleware& guard, const fs::path& incoming) -> std::pair<int, fs::path> {
    auto& files = web::Context::current().files;
    files.clear();
    web::UploadedFile f;
    f.path = incoming;
    f.filename = incoming.filename().string();
    files.push_back(std::move(f));
    const auto resp = guard({}, [] -> web::Response { return {}; });
    return {resp.status.code, files.empty() ? fs::path{} : files.front().path};
}

// uploads::allow refuses a folder that others can read.
void make_validated(const fs::path& root) {
    fs::create_directories(root / "validated");
    fs::permissions(root / "validated", fs::perms::owner_all);
}

void touch(const fs::path& p, std::string_view text = "x") {
    std::ofstream(p, std::ios::binary) << text;
}
} // namespace

TEST_CASE("uploads: a name used 10,001 times can still be uploaded", "[repro]") {
    const TempDir root;
    make_validated(root.path);
    fs::create_directories(root.path / "incoming");
    touch(root.path / "validated/image.jpg");
    for (int i = 1; i <= 10000; ++i) {
        touch(root.path / "validated" / std::format("image_{}.jpg", i), "");
    }
    touch(root.path / "incoming/image.jpg");
    const auto guard = uploads::allow({.validated_dir = root.path / "validated", .project_root = root.path});
    CHECK(store(guard, root.path / "incoming/image.jpg").first == 200);
}

TEST_CASE("uploads: two uploads of one name are both kept", "[repro]") {
    const TempDir root;
    const auto guard = uploads::allow({.validated_dir = root.path / "validated", .project_root = root.path});
    int lost = 0;
    constexpr int k_threads = 4;
    for (int round = 0; round < 500 && lost == 0; ++round) {
        fs::remove_all(root.path / "validated");
        make_validated(root.path);
        std::array<fs::path, k_threads> stored;
        std::barrier start(k_threads);
        {
            std::vector<std::jthread> threads;
            for (int t = 0; t < k_threads; ++t) {
                const auto dir = root.path / std::format("incoming{}", t);
                fs::create_directories(dir);
                touch(dir / "image.jpg");
                threads.emplace_back([&, t, dir] -> void {
                    start.arrive_and_wait();
                    stored.at(static_cast<std::size_t>(t)) = store(guard, dir / "image.jpg").second;
                });
            }
        }
        REQUIRE(std::ranges::none_of(stored, &fs::path::empty)); // every upload was accepted
        lost = k_threads - static_cast<int>(std::set(stored.begin(), stored.end()).size());
    }
    CHECK(lost == 0); // two requests hold the same path: one upload replaced the other
}

TEST_CASE("server: an error page that throws does not leak the connection", "[repro]") {
    web::on_error(web::status::not_found,
                  [](const web::Request&) -> web::Response { throw std::runtime_error("layout failed"); });
    const Pair s;
    send_raw(s.client, "GET /missing HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n");
    try {
        web::on_client(s.server, {});
    } catch (const std::exception&) { // NOLINT(bugprone-empty-catch): the event loop logs it and moves on
    }
    web::error_handlers().clear();
    const bool still_open = ::fcntl(s.server, F_GETFD) != -1;
    CHECK_FALSE(still_open);
    CHECK(drain(s.client).starts_with("HTTP/1.1 "));
    if (still_open) {
        ::close(s.server);
    }
}

TEST_CASE("server: a response cut off by the send timeout closes the connection", "[repro]") {
    const std::vector<web::Route> routes = {
        {.path = "/big",
         .get = [](const auto&) -> web::Response { return web::to_response(std::string(8 << 20, 'b')); },
         .post = {}}};
    const Pair s;
    timeout_ms(s.server, SO_SNDTIMEO, 100);
    send_raw(s.client, "GET /big HTTP/1.1\r\nHost: x\r\n\r\n");
    std::string io_buf;
    // The client reads nothing, so only part of the body is sent.
    const bool kept = web::detail::handle_client_request(s.server, routes, nullptr, io_buf, true);
    CHECK(drain(s.client).size() < (8U << 20U));
    CHECK_FALSE(kept); // the next response would land inside this body
    if (kept) {
        ::close(s.server);
    }
}

TEST_CASE("sse: a connection whose client has gone is not alive", "[repro]") {
    const Pair s;
    const web::SSEWriter writer{.fd = s.server};
    REQUIRE(writer.alive());
    send_raw(s.client, "x"); // one stray byte after the request
    ::shutdown(s.client, SHUT_RDWR);
    CHECK_FALSE(writer.alive());
    ::close(s.server);
}

TEST_CASE("sse: a carriage return in data cannot start another field", "[repro]") {
    const Pair s;
    web::SSEWriter{.fd = s.server}.send("hi\r\revent: admin\rdata: forged");
    std::string wire = drain(s.client);
    // The event stream format ends a line at \r, \n or \r\n.
    std::ranges::replace(wire, '\r', '\n');
    CHECK_FALSE(wire.contains("\nevent: admin\n"));
    ::close(s.server);
}

TEST_CASE("server: a request that drips in has a total deadline", "[repro]") {
    const Pair s;
    timeout_ms(s.server, SO_RCVTIMEO, 200);
    const auto start = Clock::now();
    const std::jthread client([&](const std::stop_token& stop) -> void {
        (void)::send(s.client, "GET / HTTP/1.1\r\nX: ", 19, 0);
        for (int i = 0; i < 40 && !stop.stop_requested(); ++i) {
            std::this_thread::sleep_for(milliseconds(50));
            (void)::send(s.client, "a", 1, 0);
        }
        ::shutdown(s.client, SHUT_WR);
    });
    (void)web::parse_request(s.server);
    CHECK(Clock::now() - start < milliseconds(1000)); // five times the timeout, and it is still reading
    ::close(s.server);
}

TEST_CASE("uploads: no form field is dropped without an error", "[repro]") {
    std::string body;
    for (int i = 1; i <= 33; ++i) {
        body += std::format("--B\r\nContent-Disposition: form-data; name=\"f{}\"\r\n\r\nv\r\n", i);
    }
    body += "--B--\r\n";
    const Pair s;
    send_raw(s.client, std::format("POST / HTTP/1.1\r\nHost: x\r\nContent-Type: multipart/form-data; boundary=B\r\n"
                                   "Content-Length: {}\r\n\r\n",
                                   body.size()) +
                           body);
    const auto req = web::parse_request(s.server);
    REQUIRE(req.form.find_view("f32").has_value());
    CHECK(req.form.find_view("f33").has_value());
    ::close(s.server);
}

TEST_CASE("uploads: a long file name is not a server error", "[repro]") {
    const std::string body = "--B\r\nContent-Disposition: form-data; name=\"f\"; filename=\"" + std::string(300, 'a') +
                             ".txt\"\r\n\r\nv\r\n--B--\r\n";
    const Pair s;
    send_raw(s.client, std::format("POST / HTTP/1.1\r\nHost: x\r\nContent-Type: multipart/form-data; boundary=B\r\n"
                                   "Content-Length: {}\r\n\r\n",
                                   body.size()) +
                           body);
    const std::vector<web::Route> routes = {
        {.path = "/", .get = {}, .post = [](const auto&) -> web::Response { return web::to_response("ok"); }}};
    web::on_client(s.server, routes);
    CHECK_FALSE(drain(s.client).starts_with("HTTP/1.1 500"));
}

TEST_CASE("csrf: a token pair planted by a sibling subdomain is refused", "[repro]") {
    const auto page = [] -> web::Response { return web::to_response("done"); };
    // The attacker loads any page and keeps the cookie and token it was given.
    const web::Request visit;
    const auto given = web::csrf::middleware(visit, page);
    const std::string cookie = std::string(given.cookies.get_view(web::csrf::k_cookie_name));
    const std::string token = visit.csrf_token;
    REQUIRE_FALSE(token.empty());

    // The victim's browser, signed in, posts the attacker's form with the attacker's cookie set for the parent domain.
    web::Request forged;
    forged.method = web::Method::POST;
    forged.path = web::Url("/transfer");
    forged.headers.data["host"] = "app.example.com";
    forged.headers.data["origin"] = "https://evil.example.com";
    forged.headers.data["sec-fetch-site"] = "same-site";
    forged.cookies.data["session"] = "victim";
    forged.cookies.data[std::string(web::csrf::k_cookie_name)] = cookie;
    forged.form.data[std::string(web::csrf::k_field_name)] = token;
    CHECK(web::csrf::middleware(forged, page).status == web::status::forbidden);
}

TEST_CASE("server: a form with too many fields is answered 413", "[repro]") {
    std::string body;
    for (std::size_t i = 0; i <= web::config::k_max_form_fields; ++i) {
        body += "a=&";
    }
    std::string parts;
    for (std::size_t i = 0; i <= web::config::k_max_form_files; ++i) {
        parts += "--B\r\nContent-Disposition: form-data; name=\"f\"; filename=\"x\"\r\n\r\nv\r\n";
    }
    parts += "--B--\r\n";
    const std::vector<web::Route> routes = {
        {.path = "/", .get = {}, .post = [](const auto&) -> web::Response { return web::to_response("ok"); }}};
    for (const auto& [type, content] : {std::pair<std::string, std::string>{"application/x-www-form-urlencoded", body},
                                        {"multipart/form-data; boundary=B", parts}}) {
        const Pair s;
        const std::jthread client([&] -> void {
            const std::string wire = std::format("POST / HTTP/1.1\r\nHost: x\r\nContent-Type: {}\r\n"
                                                 "Content-Length: {}\r\n\r\n",
                                                 type, content.size()) +
                                     content;
            for (std::string_view rest = wire; !rest.empty();) {
                const ssize_t n = ::send(s.client, rest.data(), rest.size(), 0);
                if (n <= 0) {
                    return;
                }
                rest.remove_prefix(static_cast<std::size_t>(n));
            }
        });
        web::on_client(s.server, routes);
        CHECK(drain(s.client).starts_with("HTTP/1.1 413"));
    }
}

TEST_CASE("uploads: a long name keeps its extension and whole characters", "[repro]") {
    std::string name;
    for (int i = 0; i < 150; ++i) {
        name += "\xc3\xa9";
    }
    const auto out = web::detail::sanitize_filename("a" + name + ".jpeg");
    CHECK(out.size() <= 200);
    CHECK(out.ends_with("\xc3\xa9.jpeg"));
}
