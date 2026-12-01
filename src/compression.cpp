#include <revet/web.hpp>
#include <zlib.h>

#include <cstring>
#include <optional>
#include <string>
#include <string_view>

namespace web::detail {

auto gzip_compress(std::string_view input) -> std::optional<std::string> {
    if (input.empty()) {
        return std::nullopt;
    }
    z_stream zs{};
    // 15 + 16 enables gzip header/trailer.
    if (deflateInit2(&zs, Z_DEFAULT_COMPRESSION, Z_DEFLATED, 15 + 16, 8, Z_DEFAULT_STRATEGY) != Z_OK) {
        return std::nullopt;
    }
    zs.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(input.data()));
    zs.avail_in = static_cast<uInt>(input.size());

    std::string out;
    out.resize(deflateBound(&zs, static_cast<uLong>(input.size())) + 18);
    zs.next_out = reinterpret_cast<Bytef*>(out.data());
    zs.avail_out = static_cast<uInt>(out.size());

    const int rc = deflate(&zs, Z_FINISH);
    const std::size_t total = zs.total_out;
    deflateEnd(&zs);
    if (rc != Z_STREAM_END) {
        return std::nullopt;
    }
    out.resize(total);
    return out;
}

} // namespace web::detail
