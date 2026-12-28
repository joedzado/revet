#include <catch2/catch_test_macros.hpp>
#include <revet/web.hpp>
#include <string>

TEST_CASE("PageCache caches pre-gzipped responses, handles 304, invalidates on stamp, and bounds memory",
          "[web][page_cache]") {
    web::PageCache cache(16UL * 1024UL);
    int renders = 0;
    const std::string big_body(4096, 'A');

    web::Request req;
    req.method = web::Method::GET;
    req.headers["accept-encoding"] = "gzip";

    // Cold miss renders once and caches pre-gzipped form.
    web::Response r1 = cache.get_or_render(req, "/items", 1, "text/html; charset=utf-8", [&] {
        ++renders;
        return big_body;
    });
    REQUIRE(renders == 1);
    REQUIRE(r1.status.code == 200);
    REQUIRE(r1.cached_file != nullptr);
    REQUIRE(r1.payload() == big_body);
    REQUIRE(!r1.cached_file->gzipped.empty());
    const std::string etag = r1.headers.get("ETag");
    REQUIRE(!etag.empty());

    // maybe_compress uses pre-gzipped bytes with zero recompression.
    web::detail::maybe_compress(req, r1);
    REQUIRE(r1.send_cached_gzip);
    REQUIRE(r1.headers.get("Content-Encoding") == "gzip");
    REQUIRE(r1.payload().size() < big_body.size());

    // Warm hit skips render().
    web::Response r2 = cache.get_or_render(req, "/items", 1, "text/html; charset=utf-8", [&] {
        ++renders;
        return std::string("should not run");
    });
    REQUIRE(renders == 1);
    REQUIRE(r2.payload() == big_body);
    REQUIRE(r2.headers.get("ETag") == etag);

    // Matching If-None-Match returns 304 Not Modified without rendering.
    web::Request req304 = req;
    req304.headers["if-none-match"] = etag;
    web::Response r3 = cache.get_or_render(req304, "/items", 1, "text/html; charset=utf-8", [&] {
        ++renders;
        return std::string("should not run");
    });
    REQUIRE(renders == 1);
    REQUIRE(r3.status.code == 304);
    REQUIRE(r3.payload().empty());

    // Stamp change invalidates and re-renders.
    const std::string updated(4096, 'B');
    web::Response r4 = cache.get_or_render(req, "/items", 2, "text/html; charset=utf-8", [&] {
        ++renders;
        return updated;
    });
    REQUIRE(renders == 2);
    REQUIRE(r4.payload() == updated);
    REQUIRE(r4.headers.get("ETag") != etag);

    // Bounded LRU eviction keeps bytes() <= max_bytes.
    for (int i = 0; i < 10; ++i) {
        (void)cache.get_or_render(req, "/k" + std::to_string(i), 1, "text/html; charset=utf-8",
                                  [&] { return std::string(4096, static_cast<char>('a' + i)); });
    }
    REQUIRE(cache.bytes() <= 16UL * 1024UL);
}
