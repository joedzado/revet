#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#ifdef REVET_HAS_ZLIB_NG
#include <zlib-ng.h>
#else
#include <revet/c_api.hpp>
#include <zlib.h>
#endif

namespace web::detail {

namespace {

#ifdef REVET_HAS_ZLIB_NG
struct ThreadCompressor {
    zng_stream zs{};
    bool ok = false;

    ThreadCompressor() noexcept : ok(zng_deflateInit2(&zs, 1, Z_DEFLATED, 15 + 16, 9, Z_DEFAULT_STRATEGY) == Z_OK) {}
    ~ThreadCompressor() {
        if (ok) {
            zng_deflateEnd(&zs);
        }
    }
    ThreadCompressor(const ThreadCompressor&) = delete;
    auto operator=(const ThreadCompressor&) -> ThreadCompressor& = delete;
    ThreadCompressor(ThreadCompressor&&) = delete;
    auto operator=(ThreadCompressor&&) -> ThreadCompressor& = delete;
};
#else
struct ThreadCompressor {
    z_stream zs{};
    bool ok = false;

    ThreadCompressor() noexcept : ok(deflateInit2(&zs, 1, Z_DEFLATED, 15 + 16, 9, Z_DEFAULT_STRATEGY) == Z_OK) {}
    ~ThreadCompressor() {
        if (ok) {
            deflateEnd(&zs);
        }
    }
    ThreadCompressor(const ThreadCompressor&) = delete;
    auto operator=(const ThreadCompressor&) -> ThreadCompressor& = delete;
    ThreadCompressor(ThreadCompressor&&) = delete;
    auto operator=(ThreadCompressor&&) -> ThreadCompressor& = delete;
};
#endif

} // namespace

auto gzip_compress(std::string_view input) -> std::optional<std::string> {
    // Guard against uint32_t avail_in/avail_out truncation in zlib/zlib-ng.
    if (input.empty() || input.size() > 0x7FFF'FFFFU) {
        return std::nullopt;
    }
    thread_local ThreadCompressor tc;
    if (!tc.ok) {
        return std::nullopt;
    }
#ifdef REVET_HAS_ZLIB_NG
    if (zng_deflateReset(&tc.zs) != Z_OK) {
        return std::nullopt;
    }
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): zlib-ng expects uint8_t*
    tc.zs.next_in = reinterpret_cast<const uint8_t*>(input.data());
    tc.zs.avail_in = static_cast<uint32_t>(input.size());

    const std::size_t bound = zng_deflateBound(&tc.zs, input.size()) + 18;
    std::string out;
    bool ok = false;
    out.resize_and_overwrite(bound, [&](char* buf, size_t cap) noexcept -> size_t {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): zlib-ng writes uint8_t bytes into std::string
        tc.zs.next_out = reinterpret_cast<uint8_t*>(buf);
        tc.zs.avail_out = static_cast<uint32_t>(cap);
        const int rc = zng_deflate(&tc.zs, Z_FINISH);
        if (rc != Z_STREAM_END) {
            return 0;
        }
        ok = true;
        return tc.zs.total_out;
    });
#else
    if (deflateReset(&tc.zs) != Z_OK) {
        return std::nullopt;
    }
    tc.zs.next_in = c_api::zlib_input(input);
    tc.zs.avail_in = static_cast<uInt>(input.size());

    const std::size_t bound = deflateBound(&tc.zs, static_cast<uLong>(input.size())) + 18;
    std::string out;
    bool ok = false;
    out.resize_and_overwrite(bound, [&](char* buf, size_t cap) noexcept -> size_t {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): zlib writes unsigned char bytes into std::string
        tc.zs.next_out = reinterpret_cast<Bytef*>(buf);
        tc.zs.avail_out = static_cast<uInt>(cap);
        const int rc = deflate(&tc.zs, Z_FINISH);
        if (rc != Z_STREAM_END) {
            return 0;
        }
        ok = true;
        return tc.zs.total_out;
    });
#endif
    if (!ok) {
        return std::nullopt;
    }
    return out;
}

} // namespace web::detail
