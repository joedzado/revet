#include <catch2/catch_test_macros.hpp>
#include <revet/json.hpp>
#include <revet/json_write.hpp>
#include <string>
#include <string_view>

using revet::json::Document;
using revet::json::ParseError;

TEST_CASE("JSON wrapper: basic field access") {
    const std::string json = R"({"name": "alice", "id": 123})";
    Document doc(json);

    auto name = static_cast<std::string>(doc.root().at("name"));
    const auto id = static_cast<int32_t>(doc.root().at("id"));

    REQUIRE(name == "alice");
    REQUIRE(id == 123);
}

TEST_CASE("JSON wrapper: type conversions") {
    const std::string json = R"({
      "count": 42,
      "price": 19.99,
      "is_active": true,
      "name": "item"
    })";
    Document doc(json);

    const auto count = static_cast<int32_t>(doc.root().at("count"));
    const auto price = static_cast<double>(doc.root().at("price"));
    const auto is_active = static_cast<bool>(doc.root().at("is_active"));
    auto name = static_cast<std::string>(doc.root().at("name"));

    REQUIRE(count == 42);
    REQUIRE(price == 19.99);
    REQUIRE(is_active == true);
    REQUIRE(name == "item");
}

TEST_CASE("JSON wrapper: floating point types") {
    const std::string json = R"({
      "float_val": 3.14,
      "double_val": 2.71828
    })";
    Document doc(json);

    const auto f = static_cast<float>(doc.root().at("float_val"));
    const auto d = static_cast<double>(doc.root().at("double_val"));

    REQUIRE((f > 3.1F && f < 3.2F));
    REQUIRE((d > 2.7 && d < 2.8));
}

TEST_CASE("JSON wrapper: unsigned integers") {
    const std::string json = R"({
      "u32": 4294967295,
      "u64": 18446744073709551615
    })";
    Document doc(json);

    const auto u32 = static_cast<uint32_t>(doc.root().at("u32"));
    const auto u64 = static_cast<uint64_t>(doc.root().at("u64"));

    REQUIRE(u32 > 0);
    REQUIRE(u64 > 0);
}

TEST_CASE("JSON wrapper: nested objects") {
    const std::string json = R"({
      "user": {
        "name": "alice",
        "profile": {
          "age": 30,
          "city": "NYC"
        }
      }
    })";
    Document doc(json);

    auto name = static_cast<std::string>(doc.root().at("user").at("name"));
    const auto age = static_cast<int32_t>(doc.root().at("user").at("profile").at("age"));
    auto city = static_cast<std::string>(doc.root().at("user").at("profile").at("city"));

    REQUIRE(name == "alice");
    REQUIRE(age == 30);
    REQUIRE(city == "NYC");
}

TEST_CASE("JSON wrapper: arrays") {
    const std::string json = R"({
      "tags": ["a", "b", "c"],
      "numbers": [1, 2, 3, 4, 5]
    })";
    Document doc(json);

    auto tags = static_cast<std::vector<std::string>>(doc.root().at("tags"));
    auto numbers = static_cast<std::vector<int32_t>>(doc.root().at("numbers"));

    REQUIRE(tags.size() == 3);
    REQUIRE(tags.at(0) == "a");
    REQUIRE(tags.at(1) == "b");
    REQUIRE(numbers.size() == 5);
    REQUIRE(numbers.at(2) == 3);
}

TEST_CASE("JSON wrapper: optional fields") {
    const std::string json = R"({
      "id": 123,
      "name": "alice",
      "bio": null,
      "phone": "555-1234"
    })";
    Document doc(json);

    // bio is null - check explicitly
    REQUIRE(doc.root().at("bio").is_null());

    // phone is not null and is a string
    REQUIRE(!doc.root().at("phone").is_null());
    auto phone = static_cast<std::string>(doc.root().at("phone"));
    REQUIRE(phone == "555-1234");
}

TEST_CASE("JSON wrapper: missing fields throw") {
    const std::string json = R"({"name": "alice"})";
    Document doc(json);

    REQUIRE_THROWS_AS(static_cast<std::string>(doc.root().at("missing")), ParseError);
}

TEST_CASE("JSON wrapper: type mismatch throws") {
    const std::string json = R"({"value": "not_a_number"})";
    Document doc(json);

    REQUIRE_THROWS_AS(static_cast<int32_t>(doc.root().at("value")), ParseError);
}

TEST_CASE("JSON wrapper: has() method") {
    const std::string json = R"({"name": "alice", "age": 30})";
    Document doc(json);

    REQUIRE(doc.root().has("name"));
    REQUIRE(doc.root().has("age"));
    REQUIRE(!doc.root().has("missing"));
}

TEST_CASE("JSON wrapper: null checking") {
    const std::string json = R"({
      "value": null,
      "name": "alice"
    })";
    Document doc(json);

    REQUIRE(doc.root().at("value").is_null());
    REQUIRE(!doc.root().at("name").is_null());
}

TEST_CASE("JSON wrapper: complex realistic response") {
    const std::string json = R"({
      "id": 12345,
      "user": {
        "login": "alice",
        "name": "Alice Smith",
        "email": "alice@example.com"
      },
      "repos": ["repo1", "repo2", "repo3"],
      "stats": {
        "followers": 1000,
        "rating": 4.8,
        "is_verified": true
      },
      "bio": null
    })";
    Document doc(json);

    const auto id = static_cast<int32_t>(doc.root().at("id"));
    auto login = static_cast<std::string>(doc.root().at("user").at("login"));
    const auto repos = static_cast<std::vector<std::string>>(doc.root().at("repos"));
    const auto followers = static_cast<int32_t>(doc.root().at("stats").at("followers"));
    const auto rating = static_cast<double>(doc.root().at("stats").at("rating"));
    const auto is_verified = static_cast<bool>(doc.root().at("stats").at("is_verified"));

    REQUIRE(id == 12345);
    REQUIRE(login == "alice");
    REQUIRE(repos.size() == 3);
    REQUIRE(followers == 1000);
    REQUIRE((rating > 4.7 && rating < 4.9));
    REQUIRE(is_verified == true);
    REQUIRE(doc.root().at("bio").is_null());
}

namespace {
// What quoting must produce, one byte at a time.
auto quote_reference(std::string_view s) -> std::string {
    constexpr std::string_view hex = "0123456789abcdef";
    std::string out = "\"";
    for (const char ch : s) {
        const auto u = static_cast<unsigned char>(ch);
        switch (ch) {
            case '"':
                out += "\\\"";
                break;
            case '\\':
                out += "\\\\";
                break;
            case '\n':
                out += "\\n";
                break;
            case '\r':
                out += "\\r";
                break;
            case '\t':
                out += "\\t";
                break;
            case '\b':
                out += "\\b";
                break;
            case '\f':
                out += "\\f";
                break;
            case '<':
                out += "\\u003c";
                break;
            default:
                if (u < 0x20U) {
                    out += "\\u00";
                    out += hex.at(u >> 4U);
                    out += hex.at(u & 0x0FU);
                } else {
                    out += ch;
                }
        }
    }
    out += '"';
    return out;
}
} // namespace

TEST_CASE("json: quoting matches a byte loop at every short length and escape position", "[json]") {
    size_t mismatches = 0;
    for (size_t len = 0; len <= 40; ++len) {
        std::string s(len, 'a');
        mismatches += static_cast<size_t>(revet::json::quote(s) != quote_reference(s));
        for (size_t at = 0; at < len; ++at) {
            for (const char special : {'"', '\\', '<', '\n', '\x01', '\x1f', ' ', '\x7f', '\xc3'}) {
                s.at(at) = special;
                mismatches += static_cast<size_t>(revet::json::quote(s) != quote_reference(s));
                s.at(at) = 'a';
            }
        }
    }
    CHECK(mismatches == 0);
    // Appending keeps what is already there.
    std::string out = "{\"k\":";
    revet::json::append_quoted(out, "va\"lue");
    CHECK(out == "{\"k\":\"va\\\"lue\"");
}

TEST_CASE("json: long strings quote the same as short ones", "[json]") {
    for (const size_t len : {size_t{8191}, size_t{8192}, size_t{8193}, size_t{16384}, size_t{16391}, size_t{70000}}) {
        std::string s(len, 'x');
        CHECK(revet::json::quote(s) == quote_reference(s));
        // Escapes at the ends and on both sides of each piece boundary.
        for (const size_t at : {size_t{0}, size_t{8191}, size_t{8192}, len - 1}) {
            if (at < len) {
                s.at(at) = '"';
            }
        }
        CHECK(revet::json::quote(s) == quote_reference(s));
        // The worst case, every byte growing sixfold.
        const std::string all(len, '\x02');
        CHECK(revet::json::quote(all) == quote_reference(all));
    }
}

TEST_CASE("JSON wrapper: default-constructed Value is safe") {
    revet::json::Value empty;
    REQUIRE(empty.is_null());
    REQUIRE(!empty.has("x"));
    revet::json::Value out;
    REQUIRE(!empty.try_at("x", out));
    int64_t n = 0;
    std::string s;
    REQUIRE(!empty.try_convert(n));
    REQUIRE(!empty.try_convert(s));
    REQUIRE_THROWS_AS(empty.at("x"), ParseError);
    REQUIRE_THROWS_AS(empty.at(0), ParseError);
    REQUIRE_THROWS_AS(static_cast<int32_t>(empty), ParseError);
    REQUIRE_THROWS_AS(static_cast<std::vector<int32_t>>(empty), ParseError);
}

TEST_CASE("JSON writer: append_quoted handles >8192 bytes with escapes") {
    std::string big(9000, 'a');
    big[100] = '"';
    big[5000] = '<';
    big[8999] = '\n';
    std::string out;
    revet::json::append_quoted(out, big);
    REQUIRE(out.front() == '"');
    REQUIRE(out.back() == '"');
    REQUIRE(out.contains("\\u003c"));
    REQUIRE(out.contains("\\\""));
    REQUIRE(out.contains("\\n"));
}

TEST_CASE("JSON wrapper: try_convert(float) rejects values overflowing float", "[json]") {
    Document doc(R"({"huge": 1e300, "neg": -1e300, "ok": 3.25})");
    float f = 0.0F;
    CHECK_FALSE(doc.root().at("huge").try_convert(f));
    CHECK_FALSE(doc.root().at("neg").try_convert(f));
    CHECK(doc.root().at("ok").try_convert(f));
    CHECK(f == 3.25F);
}

TEST_CASE("JSON writer: clean short string stays compact (no 6x over-allocation)", "[json]") {
    const std::string q = revet::json::quote("hello");
    CHECK(q == "\"hello\"");
    CHECK(q.capacity() <= 22);
    const std::string clean(500, 'x');
    const std::string qc = revet::json::quote(clean);
    CHECK(qc == "\"" + clean + "\"");
    CHECK(qc.capacity() < clean.size() * 2);
}

TEST_CASE("JSON wrapper: direct array conversions cover all scalar/string types and reject bad elements", "[json]") {
    Document doc(R"({
        "i32": [-1, 0, 42],
        "i64": [-9000000000, 9000000000],
        "u32": [0, 4294967295],
        "u64": [0, 18446744073709551615],
        "f": [1.5, -2.5],
        "d": [1.25, 2.5],
        "b": [true, false, true],
        "s": ["alpha", "beta"],
        "bad_i32": [1, 9000000000],
        "bad_f": [1.0, 1e300]
    })");
    const auto i32 = static_cast<std::vector<int32_t>>(doc.root().at("i32"));
    const auto i64 = static_cast<std::vector<int64_t>>(doc.root().at("i64"));
    const auto u32 = static_cast<std::vector<uint32_t>>(doc.root().at("u32"));
    const auto u64 = static_cast<std::vector<uint64_t>>(doc.root().at("u64"));
    const auto f = static_cast<std::vector<float>>(doc.root().at("f"));
    const auto d = static_cast<std::vector<double>>(doc.root().at("d"));
    const auto b = static_cast<std::vector<bool>>(doc.root().at("b"));
    const auto s = static_cast<std::vector<std::string>>(doc.root().at("s"));
    const auto sv = static_cast<std::vector<std::string_view>>(doc.root().at("s"));
    REQUIRE(i32 == std::vector<int32_t>{-1, 0, 42});
    REQUIRE(i64 == std::vector<int64_t>{-9000000000LL, 9000000000LL});
    REQUIRE(u32 == std::vector<uint32_t>{0U, 4294967295U});
    REQUIRE(u64 == std::vector<uint64_t>{0ULL, 18446744073709551615ULL});
    REQUIRE(f == std::vector<float>{1.5F, -2.5F});
    REQUIRE(d == std::vector<double>{1.25, 2.5});
    REQUIRE(b == std::vector<bool>{true, false, true});
    REQUIRE(s == std::vector<std::string>{"alpha", "beta"});
    REQUIRE(sv == std::vector<std::string_view>{"alpha", "beta"});
    REQUIRE_THROWS_AS(static_cast<std::vector<int32_t>>(doc.root().at("bad_i32")), ParseError);
    REQUIRE_THROWS_AS(static_cast<std::vector<float>>(doc.root().at("bad_f")), ParseError);
}
