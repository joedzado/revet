#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <revet/web.hpp>
#include <string>
#include <string_view>

namespace {

// A public directory with one file, and a secret next to it that must stay out of reach.
struct Tree {
    std::filesystem::path base = std::filesystem::temp_directory_path() / "revet-serve-file-test";
    Tree() {
        std::filesystem::remove_all(base);
        std::filesystem::create_directories(base / "public" / "fonts");
        std::ofstream(base / "public" / "fonts" / "a.txt") << "public";
        std::ofstream(base / "secret.txt") << "secret";
        web::set_public_root(base / "public");
    }
    ~Tree() {
        std::filesystem::remove_all(base);
        web::set_public_root({});
    }
    Tree(const Tree&) = delete;
    auto operator=(const Tree&) -> Tree& = delete;
    Tree(Tree&&) = delete;
    auto operator=(Tree&&) -> Tree& = delete;
};

} // namespace

TEST_CASE("serve_file: a file inside the public root is served", "[static]") {
    const Tree t;
    const auto r = web::serve_file("fonts/a.txt");
    REQUIRE(r.status.code == 200);
    REQUIRE(r.body == "public");
}

TEST_CASE("serve_file: nothing outside the public root is reachable", "[static]") {
    const Tree t;
    // What a decoded route param can look like.
    for (const std::string bad : std::initializer_list<std::string>{
             "../secret.txt", "fonts/../../secret.txt", "..", "fonts/../../../etc/passwd",
             (t.base / "secret.txt").string(), "/etc/passwd", ""}) {
        const auto r = web::serve_file(bad);
        INFO(bad);
        REQUIRE(r.status.code == 404);
        REQUIRE(r.body == "Not Found");
    }
}

namespace {
auto script_text(char fill, std::size_t size) -> std::string {
    std::string text;
    while (text.size() < size) {
        text += "function f() { return document.querySelector('x'); }\n";
        text += fill;
    }
    text.resize(size);
    return text;
}
auto write(const std::filesystem::path& path, std::string_view text) -> void {
    std::ofstream(path, std::ios::binary | std::ios::trunc) << text;
}
auto gzip_request() -> web::Request {
    web::Request req;
    req.headers.data["accept-encoding"] = "gzip";
    return req;
}
} // namespace

TEST_CASE("serve_file: a cached file is served and compressed the same as a fresh one", "[static][cache]") {
    const Tree t;
    web::detail::FileCache::instance().clear();
    const std::string text = script_text('a', 5000);
    write(t.base / "public" / "app.js", text);
    const auto req = gzip_request();

    for (int round = 0; round < 3; ++round) {
        auto r = web::serve_file(req, "app.js");
        REQUIRE(r.status.code == 200);
        CHECK(r.body == text);
        CHECK(static_cast<bool>(r.cached_file));
        web::detail::maybe_compress(req, r);
        CHECK(r.headers.get_view("Content-Encoding") == "gzip");
        CHECK(r.headers.get_view("Vary") == "Accept-Encoding");
        CHECK(r.body == web::detail::gzip_compress(text).value_or(""));
    }
    // A client that does not take gzip gets the plain file.
    auto plain = web::serve_file("app.js");
    web::detail::maybe_compress(web::Request{}, plain);
    CHECK(plain.body == text);
    CHECK(plain.headers.get_view("Content-Encoding").empty());
}

TEST_CASE("serve_file: a changed file is never served from the cache", "[static][cache]") {
    const Tree t;
    web::detail::FileCache::instance().clear();
    const auto path = t.base / "public" / "app.js";
    const auto req = gzip_request();

    const std::string first = script_text('a', 5000);
    write(path, first);
    CHECK(web::serve_file(req, "app.js").body == first);

    // Another size.
    const std::string longer = script_text('b', 6000);
    write(path, longer);
    auto r = web::serve_file(req, "app.js");
    CHECK(r.body == longer);
    web::detail::maybe_compress(req, r);
    CHECK(r.body == web::detail::gzip_compress(longer).value_or(""));

    // The same size at another time.
    const std::string same_size = script_text('c', 6000);
    write(path, same_size);
    std::filesystem::last_write_time(path, std::filesystem::last_write_time(path) + std::chrono::seconds(5));
    CHECK(web::serve_file(req, "app.js").body == same_size);

    // Gone.
    std::filesystem::remove(path);
    CHECK(web::serve_file(req, "app.js").status.code == 404);
}

TEST_CASE("serve_file: a body the handler changed is compressed as it now is", "[static][cache]") {
    const Tree t;
    web::detail::FileCache::instance().clear();
    const std::string text = script_text('a', 5000);
    write(t.base / "public" / "app.js", text);
    const auto req = gzip_request();
    (void)web::serve_file(req, "app.js");

    auto r = web::serve_file(req, "app.js");
    REQUIRE(static_cast<bool>(r.cached_file));
    r.body.replace(0, 8, "FUNCTION");
    const std::string changed = r.body;
    web::detail::maybe_compress(req, r);
    CHECK(r.body == web::detail::gzip_compress(changed).value_or(""));
}

TEST_CASE("serve_file: what is not cached still serves", "[static][cache]") {
    const Tree t;
    web::detail::FileCache::instance().clear();
    const auto req = gzip_request();

    // Too small to compress, and a type that is not compressed.
    write(t.base / "public" / "tiny.js", "let a = 1;");
    write(t.base / "public" / "photo.jpg", script_text('j', 5000));
    for (int round = 0; round < 2; ++round) {
        const auto tiny = web::serve_file(req, "tiny.js");
        CHECK(tiny.body == "let a = 1;");
        CHECK_FALSE(static_cast<bool>(tiny.cached_file));
        const auto photo = web::serve_file(req, "photo.jpg");
        CHECK(photo.body == script_text('j', 5000));
        CHECK_FALSE(static_cast<bool>(photo.cached_file));
    }

    // The cache turned off.
    const std::size_t before = web::config::file_cache_bytes();
    web::config::file_cache_bytes(0);
    const std::string text = script_text('a', 5000);
    write(t.base / "public" / "app.js", text);
    auto r = web::serve_file(req, "app.js");
    CHECK(r.body == text);
    CHECK_FALSE(static_cast<bool>(r.cached_file));
    web::detail::maybe_compress(req, r);
    CHECK(r.body == web::detail::gzip_compress(text).value_or(""));

    // A limit too small for the file: served, not kept. Then a limit one file fits in.
    web::config::file_cache_bytes(4000);
    CHECK_FALSE(static_cast<bool>(web::serve_file(req, "app.js").cached_file));
    web::config::file_cache_bytes(8000);
    write(t.base / "public" / "b.js", script_text('b', 5000));
    CHECK(static_cast<bool>(web::serve_file(req, "app.js").cached_file));
    CHECK(web::serve_file(req, "b.js").body == script_text('b', 5000));
    CHECK(web::serve_file(req, "app.js").body == text);
    web::config::file_cache_bytes(before);
}

TEST_CASE("serve_file: a conditional request still gets 304", "[static][cache]") {
    const Tree t;
    web::detail::FileCache::instance().clear();
    write(t.base / "public" / "app.js", script_text('a', 5000));
    const auto first = web::serve_file(gzip_request(), "app.js");
    const std::string etag(first.headers.get_view("ETag"));
    REQUIRE_FALSE(etag.empty());
    auto req = gzip_request();
    req.headers.data["if-none-match"] = etag;
    const auto again = web::serve_file(req, "app.js");
    CHECK(again.status.code == 304);
    CHECK(again.body.empty());
}
