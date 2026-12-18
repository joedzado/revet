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

TEST_CASE("serve_file: symlinks are followed inside the public root and refused when they leave it", "[static]") {
    const Tree t;
    const auto pub = t.base / "public";
    std::filesystem::create_directories(t.base / "outside");
    std::ofstream(t.base / "outside" / "o.txt") << "outside";
    std::filesystem::create_symlink(pub / "fonts" / "a.txt", pub / "alias.txt");
    std::filesystem::create_directory_symlink(pub / "fonts", pub / "type");
    std::filesystem::create_symlink(t.base / "secret.txt", pub / "leak.txt");
    std::filesystem::create_directory_symlink(t.base / "outside", pub / "out");
    std::filesystem::create_symlink(pub / "nowhere.txt", pub / "dangling.txt");

    REQUIRE(web::serve_file("alias.txt").body == "public");
    REQUIRE(web::serve_file("type/a.txt").body == "public");
    REQUIRE(web::serve_file("./fonts//a.txt").body == "public");
    for (const std::string bad : std::initializer_list<std::string>{
             "leak.txt", "out/o.txt", "out", "dangling.txt", "fonts", "fonts/", "fonts/a.txt/", "fonts/a.txt/x", ".",
             "missing.txt", "missing/a.txt", std::string("fonts/a.txt\0x", 13), std::string(5000, 'a')}) {
        const auto r = web::serve_file(bad);
        INFO(bad);
        REQUIRE(r.status.code == 404);
        REQUIRE(r.body == "Not Found");
    }
    // A sibling whose name starts with the root's name is not inside the root.
    std::filesystem::create_directories(t.base / "public-other");
    std::ofstream(t.base / "public-other" / "p.txt") << "other";
    std::filesystem::create_directory_symlink(t.base / "public-other", pub / "sib");
    REQUIRE(web::serve_file("sib/p.txt").status.code == 404);
}

TEST_CASE("serve_file: the root in force at each call is the one used", "[static]") {
    const Tree t;
    std::filesystem::create_directories(t.base / "second");
    std::ofstream(t.base / "second" / "s.txt") << "second";
    REQUIRE(web::serve_file("fonts/a.txt").status.code == 200);
    REQUIRE(web::serve_file("s.txt").status.code == 404);

    web::set_public_root(t.base / "second");
    REQUIRE(web::serve_file("s.txt").body == "second");
    REQUIRE(web::serve_file("fonts/a.txt").status.code == 404);

    // With no root set, the working directory is the root, wherever it is at the time.
    web::set_public_root({});
    const auto before = std::filesystem::current_path();
    std::filesystem::current_path(t.base / "public");
    const auto in_public = web::serve_file("fonts/a.txt");
    std::filesystem::current_path(t.base / "second");
    const auto in_second = web::serve_file("s.txt");
    const auto gone = web::serve_file("fonts/a.txt");
    std::filesystem::current_path(before);
    REQUIRE(in_public.body == "public");
    REQUIRE(in_second.body == "second");
    REQUIRE(gone.status.code == 404);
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
        CHECK(r.payload() == text);
        CHECK(static_cast<bool>(r.cached_file));
        web::detail::maybe_compress(req, r);
        CHECK(r.headers.get_view("Content-Encoding") == "gzip");
        CHECK(r.headers.get_view("Vary") == "Accept-Encoding");
        CHECK(r.payload() == web::detail::gzip_compress(text).value_or(""));
    }
    // A client that does not take gzip gets the plain file.
    auto plain = web::serve_file("app.js");
    web::detail::maybe_compress(web::Request{}, plain);
    CHECK(plain.payload() == text);
    CHECK(plain.headers.get_view("Content-Encoding").empty());
}

TEST_CASE("serve_file: a changed file is never served from the cache", "[static][cache]") {
    const Tree t;
    web::detail::FileCache::instance().clear();
    const auto path = t.base / "public" / "app.js";
    const auto req = gzip_request();

    const std::string first = script_text('a', 5000);
    write(path, first);
    CHECK(web::serve_file(req, "app.js").payload() == first);

    // Another size.
    const std::string longer = script_text('b', 6000);
    write(path, longer);
    auto r = web::serve_file(req, "app.js");
    CHECK(r.payload() == longer);
    web::detail::maybe_compress(req, r);
    CHECK(r.payload() == web::detail::gzip_compress(longer).value_or(""));

    // The same size at another time.
    const std::string same_size = script_text('c', 6000);
    write(path, same_size);
    std::filesystem::last_write_time(path, std::filesystem::last_write_time(path) + std::chrono::seconds(5));
    CHECK(web::serve_file(req, "app.js").payload() == same_size);

    // Gone.
    std::filesystem::remove(path);
    CHECK(web::serve_file(req, "app.js").status.code == 404);
}

TEST_CASE("serve_file: a cached file is sent from the cache, not copied into the body", "[static][cache]") {
    const Tree t;
    web::detail::FileCache::instance().clear();
    const std::string text = script_text('a', 5000);
    write(t.base / "public" / "app.js", text);
    const auto req = gzip_request();
    (void)web::serve_file(req, "app.js");

    auto r = web::serve_file(req, "app.js");
    REQUIRE(static_cast<bool>(r.cached_file));
    CHECK(r.body.empty());
    CHECK(r.payload().data() == r.cached_file->raw.data());
    web::detail::maybe_compress(req, r);
    CHECK(r.body.empty());
    CHECK(r.payload().data() == r.cached_file->gzipped.data());
}

TEST_CASE("serve_file: a body the handler sets is sent and compressed instead of the file", "[static][cache]") {
    const Tree t;
    web::detail::FileCache::instance().clear();
    const std::string text = script_text('a', 5000);
    write(t.base / "public" / "app.js", text);
    const auto req = gzip_request();
    (void)web::serve_file(req, "app.js");

    // To change the file's bytes, a handler copies them out of the cache first.
    auto r = web::serve_file(req, "app.js");
    REQUIRE(static_cast<bool>(r.cached_file));
    r.body = std::string(r.payload());
    r.body.replace(0, 8, "FUNCTION");
    const std::string changed = r.body;
    web::detail::maybe_compress(req, r);
    CHECK(r.payload() == web::detail::gzip_compress(changed).value_or(""));
    // The cached file itself is untouched.
    CHECK(web::serve_file("app.js").payload() == text);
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
        CHECK(tiny.payload() == "let a = 1;");
        CHECK_FALSE(static_cast<bool>(tiny.cached_file));
        const auto photo = web::serve_file(req, "photo.jpg");
        CHECK(photo.payload() == script_text('j', 5000));
        CHECK_FALSE(static_cast<bool>(photo.cached_file));
    }

    // The cache turned off.
    const std::size_t before = web::config::file_cache_bytes();
    web::config::file_cache_bytes(0);
    const std::string text = script_text('a', 5000);
    write(t.base / "public" / "app.js", text);
    auto r = web::serve_file(req, "app.js");
    CHECK(r.payload() == text);
    CHECK_FALSE(static_cast<bool>(r.cached_file));
    web::detail::maybe_compress(req, r);
    CHECK(r.payload() == web::detail::gzip_compress(text).value_or(""));

    // A limit too small for the file: served, not kept. Then a limit one file fits in.
    web::config::file_cache_bytes(4000);
    CHECK_FALSE(static_cast<bool>(web::serve_file(req, "app.js").cached_file));
    web::config::file_cache_bytes(8000);
    write(t.base / "public" / "b.js", script_text('b', 5000));
    CHECK(static_cast<bool>(web::serve_file(req, "app.js").cached_file));
    CHECK(web::serve_file(req, "b.js").payload() == script_text('b', 5000));
    CHECK(web::serve_file(req, "app.js").payload() == text);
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
