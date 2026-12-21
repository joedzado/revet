#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <format>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <poll.h>
#include <ranges>
#include <sodium.h>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <unistd.h>
#include <utility>
#include <zlib.h>

#if defined(__ARM_NEON) || defined(__aarch64__)
#include <arm_neon.h>
#elifdef __AVX2__
#include <immintrin.h>
#endif

#include "c_api.hpp"
#include "hash.hpp"

// RFC 6455 WebSocket: handshake, frame codec, and a server-side connection.

namespace web::ws {

inline constexpr std::string_view k_guid = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
inline constexpr size_t k_max_message = size_t{1} << 24;           // 16 MiB per reassembled message
inline constexpr int k_idle_timeout_ms = 30'000;                   // ping after this much silence
inline constexpr int k_max_connections = 256;                      // process-wide cap on open sockets
inline constexpr int k_send_timeout_ms = 5'000;                    // a stalled peer can't hold the write lock forever
inline constexpr auto k_frame_deadline = std::chrono::seconds(10); // bounds a slow-drip frame, not just one recv
inline constexpr int k_max_final_blocks = 16;                      // deflate streams in one compressed message
inline constexpr size_t k_read_ahead = size_t{64} << 10;           // memory taken before a frame's bytes arrive
inline constexpr size_t k_max_buffered = size_t{256} << 20;        // bytes held by in-flight messages, process-wide

enum class Opcode : uint8_t {
    Continuation = 0x0,
    Text = 0x1,
    Binary = 0x2,
    Close = 0x8,
    Ping = 0x9,
    Pong = 0xA,
};

enum class CloseCode : uint16_t {
    Normal = 1000,
    GoingAway = 1001,
    Protocol = 1002,
    InvalidData = 1007,
    TooBig = 1009,
    TryAgainLater = 1013,
};

struct Error : std::runtime_error {
    using std::runtime_error::runtime_error;
};

struct Message {
    bool binary = false;
    std::string data;
};

namespace detail {

// Bytes held by in-flight messages across all connections. A message holds what it has reassembled so far.
inline auto buffered_total() -> std::atomic<size_t>& {
    static std::atomic<size_t> total{0};
    return total;
}

// One message's share of buffered_total(); released when the message is returned or abandoned.
class Budget {
public:
    Budget() = default;
    Budget(const Budget&) = delete;
    auto operator=(const Budget&) -> Budget& = delete;
    Budget(Budget&&) = delete;
    auto operator=(Budget&&) -> Budget& = delete;
    ~Budget() {
        buffered_total().fetch_sub(held_);
    }

    [[nodiscard]] auto reserve(size_t n) -> bool {
        if (buffered_total().fetch_add(n) + n > k_max_buffered) {
            buffered_total().fetch_sub(n);
            return false;
        }
        held_ += n;
        return true;
    }

private:
    size_t held_ = 0;
};

// Strict UTF-8 (RFC 3629): no overlongs, no surrogates, nothing above U+10FFFF.
// simdjson's SIMD validator; defined in src/json.cpp to keep simdjson.h out of headers.
auto utf8_valid(std::string_view s) noexcept -> bool;

// NOLINTBEGIN(cppcoreguidelines-pro-bounds-pointer-arithmetic,cppcoreguidelines-pro-type-reinterpret-cast,cppcoreguidelines-pro-bounds-avoid-unchecked-container-access,cppcoreguidelines-pro-bounds-constant-array-index)
inline void unmask_copy(char* dst, const char* src, size_t len, const std::array<char, 4>& mask,
                        uint64_t offset) noexcept {
    const auto rot = static_cast<unsigned>(offset & 3U);
    std::array<uint8_t, 4> m{};
    for (unsigned k = 0; k < 4; ++k) {
        m[k] = static_cast<uint8_t>(mask[(rot + k) & 3U]);
    }
    uint32_t m32 = 0;
    std::memcpy(&m32, m.data(), sizeof(m32));

    auto* d = reinterpret_cast<uint8_t*>(dst);
    const auto* s = reinterpret_cast<const uint8_t*>(src);
    size_t i = 0;
#if defined(__ARM_NEON) || defined(__aarch64__)
    const uint8x16_t vmask = vreinterpretq_u8_u32(vdupq_n_u32(m32));
    while (i + 64 <= len) {
        vst1q_u8(d + i, veorq_u8(vld1q_u8(s + i), vmask));
        vst1q_u8(d + i + 16, veorq_u8(vld1q_u8(s + i + 16), vmask));
        vst1q_u8(d + i + 32, veorq_u8(vld1q_u8(s + i + 32), vmask));
        vst1q_u8(d + i + 48, veorq_u8(vld1q_u8(s + i + 48), vmask));
        i += 64;
    }
    while (i + 16 <= len) {
        vst1q_u8(d + i, veorq_u8(vld1q_u8(s + i), vmask));
        i += 16;
    }
#elifdef __AVX2__
    const __m256i vmask = _mm256_set1_epi32(static_cast<int>(m32));
    while (i + 32 <= len) {
        const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s + i));
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(d + i), _mm256_xor_si256(v, vmask));
        i += 32;
    }
#endif
    const uint64_t m64 = static_cast<uint64_t>(m32) | (static_cast<uint64_t>(m32) << 32U);
    while (i + 8 <= len) {
        uint64_t w = 0;
        std::memcpy(&w, s + i, sizeof(w));
        w ^= m64;
        std::memcpy(d + i, &w, sizeof(w));
        i += 8;
    }
    for (; i < len; ++i) {
        d[i] = static_cast<uint8_t>(s[i] ^ m[i & 3U]);
    }
}

inline void unmask_bytes(char* data, size_t len, const std::array<char, 4>& mask, uint64_t offset) noexcept {
    unmask_copy(data, data, len, mask, offset);
}
// NOLINTEND(cppcoreguidelines-pro-bounds-pointer-arithmetic,cppcoreguidelines-pro-type-reinterpret-cast,cppcoreguidelines-pro-bounds-avoid-unchecked-container-access,cppcoreguidelines-pro-bounds-constant-array-index)

// Length of the trailing, possibly incomplete UTF-8 sequence in s; bytes before it can be validated now.
inline auto utf8_cut(std::string_view s) -> size_t {
    for (size_t back = 1; back <= 3 && back <= s.size(); ++back) {
        const auto b = static_cast<uint8_t>(s.at(s.size() - back));
        if ((b & 0xC0) == 0x80) {
            continue;
        }
        size_t need = 1;
        if ((b & 0xE0) == 0xC0) {
            need = 2;
        } else if ((b & 0xF0) == 0xE0) {
            need = 3;
        } else if ((b & 0xF8) == 0xF0) {
            need = 4;
        }
        return back < need ? s.size() - back : s.size();
    }
    return s.size();
}

// True if an incomplete trailing sequence can still become valid UTF-8 (RFC 3629 table 3-7).
// Rejects a bad lead byte or an out-of-range second byte now, instead of at the end of the message.
inline auto utf8_tail_ok(std::string_view tail) -> bool {
    if (tail.empty()) {
        return true;
    }
    const auto lead = static_cast<uint8_t>(tail.at(0));
    uint8_t lo2 = 0x80;
    uint8_t hi2 = 0xBF;
    if (lead < 0xC2 || lead > 0xF4) {
        return false;
    }
    if (lead == 0xE0) {
        lo2 = 0xA0;
    } else if (lead == 0xED) {
        hi2 = 0x9F;
    } else if (lead == 0xF0) {
        lo2 = 0x90;
    } else if (lead == 0xF4) {
        hi2 = 0x8F;
    }
    // The second byte has the lead's range; later ones are plain continuation bytes.
    return std::ranges::all_of(std::views::zip(std::views::iota(1UZ), tail.substr(1)),
                               [&](const auto& indexed) -> bool {
                                   const auto [i, c] = indexed;
                                   const auto b = static_cast<uint8_t>(c);
                                   return i == 1 ? (b >= lo2 && b <= hi2) : (b >= 0x80 && b <= 0xBF);
                               });
}

// Codes a peer may send. 1004, 1005, 1006 and 1015 are reserved and never on the wire.
// 1012–1014 are registry additions after RFC 6455.
inline auto close_code_valid(uint16_t code) -> bool {
    return (code >= 1000 && code <= 1003) || (code >= 1007 && code <= 1014) || (code >= 3000 && code <= 4999);
}

} // namespace detail

// Sec-WebSocket-Accept value for a client's Sec-WebSocket-Key.
inline auto accept_key(std::string_view client_key) -> std::string {
    std::array<char, 96> stack_buf{};
    std::string heap_buf;
    std::string_view joined;
    const size_t total = client_key.size() + k_guid.size();
    if (total <= stack_buf.size()) {
        std::memcpy(stack_buf.data(), client_key.data(), client_key.size());
        std::memcpy(stack_buf.data() + client_key.size(), k_guid.data(), k_guid.size());
        joined = std::string_view(stack_buf.data(), total);
    } else {
        heap_buf.reserve(total);
        heap_buf.append(client_key);
        heap_buf.append(k_guid);
        joined = heap_buf;
    }
    const auto digest = hash::sha1(joined);
    std::string out(sodium_base64_ENCODED_LEN(digest.size(), sodium_base64_VARIANT_ORIGINAL), '\0');
    sodium_bin2base64(out.data(), out.size(), digest.data(), digest.size(), sodium_base64_VARIANT_ORIGINAL);
    out.resize(std::strlen(out.c_str()));
    return out;
}

// Sec-WebSocket-Key must be base64 of exactly 16 random bytes (RFC 6455 §4.1).
inline auto valid_key(std::string_view key) -> bool {
    std::array<unsigned char, 16> raw{};
    size_t raw_len = 0;
    return sodium_base642bin(raw.data(), raw.size(), key.data(), key.size(), nullptr, &raw_len, nullptr,
                             sodium_base64_VARIANT_ORIGINAL) == 0 &&
           raw_len == raw.size();
}

// Server-to-client frame: unmasked, single fragment unless fin is false.
inline auto encode_frame(Opcode op, std::string_view payload, bool fin = true, bool rsv1 = false) -> std::string {
    std::string out;
    out.reserve(payload.size() + 10);
    out += static_cast<char>((fin ? 0x80U : 0x00U) | (rsv1 ? 0x40U : 0x00U) | static_cast<uint8_t>(op));
    const size_t n = payload.size();
    if (n < 126) {
        out += static_cast<char>(n);
    } else if (n <= 0xFFFF) {
        out += static_cast<char>(126);
        out += static_cast<char>((n >> 8) & 0xFF);
        out += static_cast<char>(n & 0xFF);
    } else {
        out += static_cast<char>(127);
        for (int i = 7; i >= 0; --i) {
            out += static_cast<char>((static_cast<uint64_t>(n) >> (static_cast<unsigned>(i) * 8U)) & 0xFFU);
        }
    }
    out += payload;
    return out;
}

// permessage-deflate (RFC 7692): what the server agreed to, and the response line that says so.
struct Deflate {
    bool enabled = false;
    bool server_no_ctx = false; // the client asked us to reset our compressor after each message
    int server_bits = 15;       // our compression window
    std::string response;       // value for Sec-WebSocket-Extensions
};

namespace detail {

// `s` without leading and trailing characters from `chars`.
inline auto trim(std::string_view s, std::string_view chars = " ") -> std::string_view {
    const auto first = s.find_first_not_of(chars);
    if (first == std::string_view::npos) {
        return {};
    }
    return s.substr(first, s.find_last_not_of(chars) - first + 1);
}

inline auto lower(std::string_view s) -> std::string {
    return s | std::views::transform([](char c) -> char {
               return static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
           }) |
           std::ranges::to<std::string>();
}

// A window size in 8..15, optionally quoted. nullopt for anything else.
inline auto window_bits(std::string_view v) -> std::optional<int> {
    if (v.size() >= 2 && v.front() == '"' && v.back() == '"') {
        v = v.substr(1, v.size() - 2);
    }
    if (v.empty() || v.size() > 2) {
        return std::nullopt;
    }
    int n = 0;
    const auto [ptr, ec] = std::from_chars(v.data(), v.data() + v.size(), n);
    if (ec != std::errc{} || ptr != v.data() + v.size() || n < 8 || n > 15) {
        return std::nullopt;
    }
    return n;
}

} // namespace detail

namespace detail {
// One offer's agreement, or nullopt when it isn't permessage-deflate or has a parameter we can't honor.
inline auto accept_deflate_offer(std::string_view offer) -> std::optional<Deflate> {
    const auto semi = offer.find(';');
    if (lower(trim(offer.substr(0, semi))) != "permessage-deflate") {
        return std::nullopt;
    }
    std::string_view rest = semi == std::string_view::npos ? std::string_view{} : offer.substr(semi + 1);
    if (rest.ends_with(';')) {
        rest.remove_suffix(1); // a trailing ';' ends the list rather than adding an empty parameter
    }

    Deflate d;
    d.enabled = true;
    std::string response = "permessage-deflate";
    bool seen_sn = false;
    bool seen_cn = false;
    bool seen_sb = false;
    bool seen_cb = false;
    for (auto part : rest | std::views::split(';')) {
        const auto param = trim(std::string_view(part));
        const auto eq = param.find('=');
        const auto key = lower(trim(param.substr(0, eq)));
        const bool has_value = eq != std::string_view::npos;
        const auto value = has_value ? trim(param.substr(eq + 1)) : std::string_view{};

        if (key == "server_no_context_takeover" && !has_value && !seen_sn) {
            seen_sn = true;
            d.server_no_ctx = true;
            response += "; server_no_context_takeover";
        } else if (key == "client_no_context_takeover" && !has_value && !seen_cn) {
            // Accepted but not echoed: the client may keep its context, so our inflater always keeps its.
            seen_cn = true;
        } else if (key == "server_max_window_bits" && !seen_sb) {
            seen_sb = true;
            if (has_value) {
                // zlib cannot make a raw 8-bit window, so 8 is declined rather than rounded up.
                const auto bits = window_bits(value);
                if (!bits || *bits == 8) {
                    return std::nullopt;
                }
                d.server_bits = *bits;
                response += std::format("; server_max_window_bits={}", *bits);
            }
        } else if (key == "client_max_window_bits" && !seen_cb) {
            seen_cb = true;
            if (has_value && !window_bits(value)) {
                return std::nullopt;
            }
        } else {
            return std::nullopt;
        }
    }
    d.response = std::move(response);
    return d;
}
} // namespace detail

// Picks the first permessage-deflate offer we can accept; anything we can't honor is declined.
inline auto negotiate_deflate(std::string_view header) -> Deflate {
    for (auto offer : header | std::views::split(',')) {
        if (auto d = detail::accept_deflate_offer(detail::trim(std::string_view(offer)))) {
            return *d;
        }
    }
    return {};
}

// Counts open WebSocket connections process-wide; holds one slot for its lifetime.
class Slot {
public:
    [[nodiscard]] static auto acquire() -> std::optional<Slot> {
        auto& live = counter();
        if (live.fetch_add(1) >= k_max_connections) {
            live.fetch_sub(1);
            return std::nullopt;
        }
        return Slot{};
    }
    Slot(Slot&& other) noexcept : owns_(std::exchange(other.owns_, false)) {}
    auto operator=(Slot&&) -> Slot& = delete;
    Slot(const Slot&) = delete;
    auto operator=(const Slot&) -> Slot& = delete;
    ~Slot() {
        if (owns_) {
            counter().fetch_sub(1);
        }
    }

    [[nodiscard]] static auto in_use() -> int {
        return counter().load();
    }

private:
    Slot() = default;
    static auto counter() -> std::atomic<int>& {
        static std::atomic<int> live{0};
        return live;
    }
    bool owns_ = true;
};

// Server-side connection. Owns the socket: it closes when the last shared_ptr goes away.
// The handler's Conn& is valid only while the handler runs, on its thread. Other threads
// keep a weak_from_this() handle and lock it for each send; writes are serialized.
class Conn : public std::enable_shared_from_this<Conn> {
public:
    // Takes a slot itself; nullptr when the process is at k_max_connections.
    [[nodiscard]] static auto make(int fd, int idle_timeout_ms = k_idle_timeout_ms) -> std::shared_ptr<Conn> {
        auto slot = Slot::acquire();
        if (!slot) {
            return nullptr;
        }
        return make(fd, std::move(*slot), idle_timeout_ms);
    }
    // The slot is released when the connection's fd is closed, however many references outlive the handler.
    [[nodiscard]] static auto make(int fd, Slot slot,
                                   int idle_timeout_ms = k_idle_timeout_ms) -> std::shared_ptr<Conn> {
        // Non-blocking, with the waits in wait_for(): a blocking send takes its time limit anew for every few bytes
        // a slow peer accepts, and macOS ignores MSG_DONTWAIT when sending.
        // NOLINTBEGIN(cppcoreguidelines-pro-type-vararg,*-signed-bitwise): POSIX fcntl and its int flags
        if (const int flags = ::fcntl(fd, F_GETFL, 0); flags >= 0) {
            (void)::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
        }
        // NOLINTEND(cppcoreguidelines-pro-type-vararg,*-signed-bitwise)
        timeval send_tv{.tv_sec = k_send_timeout_ms / 1000, .tv_usec = (k_send_timeout_ms % 1000) * 1000};
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &send_tv, sizeof(send_tv));
        return std::shared_ptr<Conn>(new Conn(fd, std::move(slot), idle_timeout_ms));
    }
    ~Conn() {
        if (deflate_) {
            deflateEnd(&zout_);
            inflateEnd(&zin_);
        }
        ::close(fd_);
    }
    Conn(const Conn&) = delete;
    auto operator=(const Conn&) -> Conn& = delete;
    Conn(Conn&&) = delete;
    auto operator=(Conn&&) -> Conn& = delete;

    [[nodiscard]] auto open() const -> bool {
        return open_.load();
    }

    // Switches on permessage-deflate for this connection; call once, right after the 101 is sent.
    void set_deflate(const Deflate& d) {
        if (!d.enabled) {
            return;
        }
        if (deflateInit2(&zout_, Z_DEFAULT_COMPRESSION, Z_DEFLATED, -d.server_bits, 8, Z_DEFAULT_STRATEGY) != Z_OK) {
            throw Error("zlib initialization failed");
        }
        if (inflateInit2(&zin_, -15) != Z_OK) {
            deflateEnd(&zout_);
            throw Error("zlib initialization failed");
        }
        deflate_ = true;
        server_no_ctx_ = d.server_no_ctx;
    }

    // Bytes that arrived after the upgrade request's headers; consumed before the socket is read.
    void prime(std::string bytes) {
        inbuf_ = std::move(bytes);
        inbuf_pos_ = 0;
    }

    // Next data message, or nullopt once the peer closes or stops answering pings.
    // Throws Error after sending a close frame on protocol violations.
    auto recv() -> std::optional<Message> {
        Message msg;
        bool in_fragment = false;
        bool compressed = false; // the current message arrived with RSV1 set
        bool ping_outstanding = false;
        std::string utf8_pending; // trailing bytes of a text message split mid-codepoint
        detail::Budget held;      // what this message holds in the process-wide budget

        // Appends decoded message bytes; text is checked for UTF-8 as it arrives.
        auto absorb = [&](std::string_view bytes) -> void {
            if (msg.data.size() + bytes.size() > k_max_message) {
                fail(CloseCode::TooBig, "message too large");
            }
            if (!msg.binary) {
                std::string_view rest = bytes;
                if (!utf8_pending.empty()) {
                    // Complete the split codepoint on stack (<= 6 bytes) instead of copying a multi-MB fragment.
                    size_t take = 0;
                    while (take < rest.size() && take < 3 && (static_cast<uint8_t>(rest[take]) & 0xC0U) == 0x80U) {
                        ++take;
                    }
                    std::array<char, 8> bridge{};
                    const size_t blen = utf8_pending.size() + take;
                    if (blen > bridge.size()) {
                        fail(CloseCode::InvalidData, "invalid UTF-8 in text message");
                    }
                    std::memcpy(bridge.data(), utf8_pending.data(), utf8_pending.size());
                    if (take > 0) {
                        std::memcpy(bridge.data() + utf8_pending.size(), rest.data(), take);
                    }
                    const std::string_view bview(bridge.data(), blen);
                    const size_t bcut = detail::utf8_cut(bview);
                    if (!detail::utf8_valid(bview.substr(0, bcut)) || !detail::utf8_tail_ok(bview.substr(bcut))) {
                        fail(CloseCode::InvalidData, "invalid UTF-8 in text message");
                    }
                    rest.remove_prefix(take);
                    if (bcut < blen) {
                        // Still incomplete: only legal if this fragment had no more bytes after continuation bytes.
                        if (!rest.empty()) {
                            fail(CloseCode::InvalidData, "invalid UTF-8 in text message");
                        }
                        utf8_pending.assign(bview.substr(bcut));
                    } else {
                        utf8_pending.clear();
                    }
                }
                if (!rest.empty()) {
                    const size_t cut = detail::utf8_cut(rest);
                    if (!detail::utf8_valid(rest.substr(0, cut)) || !detail::utf8_tail_ok(rest.substr(cut))) {
                        fail(CloseCode::InvalidData, "invalid UTF-8 in text message");
                    }
                    utf8_pending.assign(rest.substr(cut));
                }
            }
            if (!held.reserve(bytes.size())) {
                fail(CloseCode::TryAgainLater, "too many bytes buffered");
            }
            msg.data += bytes;
        };

        int final_blocks = 0;         // in this message
        bool at_stream_start = false; // the last block was final and nothing has followed it

        // Runs compressed bytes through the inflater. Z_SYNC_FLUSH only at the end of a message.
        auto inflate_into = [&](std::string_view input, int flush) -> void {
            zin_.next_in = c_api::zlib_input(input);
            zin_.avail_in = static_cast<uInt>(input.size());
            std::array<unsigned char, 16384> out{};
            // Until inflate leaves room in the buffer, there may be more output.
            for (bool more = true; more;) {
                zin_.next_out = out.data();
                zin_.avail_out = static_cast<uInt>(out.size());
                const int rc = inflate(&zin_, flush);
                if (rc == Z_NEED_DICT || rc == Z_DATA_ERROR || rc == Z_MEM_ERROR || rc == Z_STREAM_ERROR) {
                    fail(CloseCode::InvalidData, "invalid permessage-deflate data");
                }
                absorb(c_api::chars(std::span<const unsigned char>(out)).substr(0, out.size() - zin_.avail_out));
                more = zin_.avail_out == 0;
                if (rc == Z_STREAM_END) {
                    // RFC 7692 §7.2.3.4: a final block may be followed by more blocks. Each restart copies the
                    // 32 KiB window for as little as 2 bytes of input, so their number is limited.
                    if (++final_blocks > k_max_final_blocks) {
                        fail(CloseCode::InvalidData, "too many final deflate blocks");
                    }
                    restart_inflate();
                    more = zin_.avail_in > 0;
                    at_stream_start = !more;
                } else {
                    at_stream_start = false;
                }
            }
        };

        while (open_.load()) {
            IoStatus st = IoStatus::Ok;
            const auto head = read_header(st);
            if (st == IoStatus::Timeout) {
                if (ping_outstanding) {
                    close(CloseCode::GoingAway);
                    return std::nullopt;
                }
                if (!write(Opcode::Ping, "")) {
                    return std::nullopt;
                }
                ping_outstanding = true;
                continue;
            }
            if (!head) {
                open_ = false;
                return std::nullopt;
            }
            ping_outstanding = false;

            const auto op = head->op;
            if (op == Opcode::Ping) {
                const auto payload = read_control(*head, st);
                if (!payload) {
                    open_ = false;
                    return std::nullopt;
                }
                write(Opcode::Pong, *payload);
                continue;
            }
            if (op == Opcode::Pong) {
                if (!read_control(*head, st)) {
                    open_ = false;
                    return std::nullopt;
                }
                continue;
            }
            if (op == Opcode::Close) {
                const auto payload = read_control(*head, st);
                if (!payload) {
                    open_ = false;
                    return std::nullopt;
                }
                validate_close_payload(*payload);
                {
                    const std::scoped_lock lock(write_mu_);
                    if (open_.exchange(false)) {
                        send_all(encode_frame(Opcode::Close, *payload));
                        ::shutdown(fd_, SHUT_RDWR);
                    }
                }
                return std::nullopt;
            }
            if (op == Opcode::Continuation) {
                if (!in_fragment) {
                    fail(CloseCode::Protocol, "unexpected continuation frame");
                }
                if (head->rsv1) {
                    fail(CloseCode::Protocol, "RSV1 on a continuation frame");
                }
            } else {
                if (in_fragment) {
                    fail(CloseCode::Protocol, "data frame inside fragmented message");
                }
                msg.binary = op == Opcode::Binary;
                compressed = head->rsv1;
                in_fragment = !head->fin;
            }
            // Compressed sizes don't bound the message; the decoded size is checked in absorb().
            if (!compressed && msg.data.size() + head->len > k_max_message) {
                fail(CloseCode::TooBig, "message too large");
            }
            if (!compressed && head->len > 0) {
                // Fast path: read directly into msg.data and unmask in place (zero intermediate copy).
                const auto flen = static_cast<size_t>(head->len);
                const size_t base = msg.data.size();
                size_t done = 0;
                bool ok = true;
                // The length is only the peer's word, so memory is taken as the bytes arrive, doubling each round.
                while (ok && done < flen) {
                    const size_t end = done + std::min(flen - done, std::max(k_read_ahead, done));
                    if (!held.reserve(end - done)) {
                        fail(CloseCode::TryAgainLater, "too many bytes buffered");
                    }
                    // NOLINTBEGIN(cppcoreguidelines-pro-bounds-pointer-arithmetic)
                    msg.data.resize_and_overwrite(base + end, [&](char* buf, size_t /*cap*/) noexcept -> size_t {
                        if (inbuf_pos_ < inbuf_.size()) {
                            const size_t take = std::min(end - done, inbuf_.size() - inbuf_pos_);
                            detail::unmask_copy(buf + base + done, inbuf_.data() + inbuf_pos_, take, head->mask, done);
                            inbuf_pos_ += take;
                            if (inbuf_pos_ == inbuf_.size()) {
                                inbuf_.clear();
                                inbuf_pos_ = 0;
                            }
                            done += take;
                        }
                        while (done < end) {
                            const size_t got = read_some(buf + base + done, end - done, st);
                            if (got == 0) {
                                if (st == IoStatus::Timeout) {
                                    st = IoStatus::Closed;
                                }
                                ok = false;
                                break;
                            }
                            detail::unmask_bytes(buf + base + done, got, head->mask, done);
                            done += got;
                        }
                        return base + done;
                    });
                    // NOLINTEND(cppcoreguidelines-pro-bounds-pointer-arithmetic)
                }
                if (!ok) {
                    open_ = false;
                    return std::nullopt;
                }
                if (!msg.binary) {
                    const std::string_view added(msg.data.data() + base, flen);
                    std::string joined;
                    std::string_view view = added;
                    if (!utf8_pending.empty()) {
                        joined.reserve(utf8_pending.size() + added.size());
                        joined.append(utf8_pending);
                        joined.append(added);
                        view = joined;
                    }
                    const size_t cut = detail::utf8_cut(view);
                    if (!detail::utf8_valid(view.substr(0, cut)) || !detail::utf8_tail_ok(view.substr(cut))) {
                        fail(CloseCode::InvalidData, "invalid UTF-8 in text message");
                    }
                    utf8_pending.assign(view.substr(cut));
                }
                if (head->fin) {
                    if (!msg.binary && !utf8_pending.empty()) {
                        fail(CloseCode::InvalidData, "incomplete UTF-8 at end of message");
                    }
                    return msg;
                }
                continue;
            }

            const bool ok =
                compressed
                    ? read_payload(*head, st, [&](std::string_view bytes) -> void { inflate_into(bytes, Z_NO_FLUSH); })
                    : read_payload(*head, st, [&](std::string_view bytes) -> void { absorb(bytes); });
            if (!ok) {
                open_ = false;
                return std::nullopt;
            }
            if (head->fin) {
                // After a final block with nothing behind it there is no block for these bytes to complete.
                if (compressed && !at_stream_start) {
                    // RFC 7692 §7.2.2: the removed 00 00 FF FF is restored before the final flush.
                    inflate_into(std::string_view("\0\0\xff\xff", 4), Z_SYNC_FLUSH);
                }
                if (!utf8_pending.empty()) {
                    fail(CloseCode::InvalidData, "truncated UTF-8 in text message");
                }
                return msg;
            }
        }
        return std::nullopt;
    }

    // Returns false if the connection is closed or the write failed.
    auto send_text(std::string_view text) -> bool {
        return write(Opcode::Text, text);
    }
    auto send_binary(std::string_view bytes) -> bool {
        return write(Opcode::Binary, bytes);
    }

    void close(CloseCode code = CloseCode::Normal) {
        const auto raw = static_cast<uint16_t>(code);
        const std::string payload{static_cast<char>(raw >> 8), static_cast<char>(raw & 0xFF)};
        const std::scoped_lock lock(write_mu_);
        if (!open_.exchange(false)) {
            return;
        }
        send_all(encode_frame(Opcode::Close, payload));
        // Wakes a recv() blocked on another thread; the handler then sees nullopt.
        ::shutdown(fd_, SHUT_RDWR);
    }

private:
    Conn(int fd, Slot slot, int idle_timeout_ms)
        : fd_(fd), idle_timeout_ms_(idle_timeout_ms > 0 ? idle_timeout_ms : -1), slot_(std::move(slot)) {}

    enum class IoStatus : std::uint8_t { Ok, Closed, Timeout };

    struct Header {
        bool fin = false;
        bool rsv1 = false;
        Opcode op = Opcode::Continuation;
        uint64_t len = 0;
        std::array<char, 4> mask{};
    };

    [[noreturn]] void fail(CloseCode code, const char* why) {
        close(code);
        throw Error(why);
    }

    void validate_close_payload(const std::string& payload) {
        if (payload.empty()) {
            return;
        }
        if (payload.size() == 1) {
            fail(CloseCode::Protocol, "close payload of one byte");
        }
        const auto code = static_cast<uint16_t>((static_cast<unsigned>(static_cast<uint8_t>(payload.at(0))) << 8U) |
                                                static_cast<unsigned>(static_cast<uint8_t>(payload.at(1))));
        if (!detail::close_code_valid(code)) {
            fail(CloseCode::Protocol, "invalid close code");
        }
        if (payload.size() > 2 && !detail::utf8_valid(std::string_view(payload).substr(2))) {
            fail(CloseCode::InvalidData, "invalid UTF-8 in close reason");
        }
    }

    // Reads 1 to n bytes, or returns 0 with st set: Timeout if the socket timed out before any byte, else Closed.
    auto read_some(char* buf, size_t n, IoStatus& st) -> size_t {
        if (inbuf_pos_ < inbuf_.size()) {
            const size_t avail = inbuf_.size() - inbuf_pos_;
            const size_t take = std::min(n, avail);
            std::memcpy(buf, inbuf_.data() + inbuf_pos_, take);
            inbuf_pos_ += take;
            if (inbuf_pos_ == inbuf_.size()) {
                inbuf_.clear();
                inbuf_pos_ = 0;
            }
            return take;
        }
        while (true) {
            const ssize_t r = ::recv(fd_, buf, n, 0);
            if (r > 0) {
                const auto now = std::chrono::steady_clock::now();
                if (frame_deadline_ == std::chrono::steady_clock::time_point::max()) {
                    frame_deadline_ = now + k_frame_deadline; // armed by the frame's first byte, not by idle time
                }
                if (now > frame_deadline_) {
                    st = IoStatus::Closed;
                    return 0;
                }
                return static_cast<size_t>(r);
            }
            if (r < 0 && errno == EINTR) {
                continue;
            }
            if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                if (wait_for(POLLIN, idle_timeout_ms_)) {
                    continue;
                }
                st = st == IoStatus::Ok ? IoStatus::Timeout : IoStatus::Closed;
                return 0;
            }
            st = IoStatus::Closed;
            return 0;
        }
    }

    // Reads exactly n bytes. A timeout before any byte arrives reports Timeout; one mid-read is a close.
    auto read_exact(char* buf, size_t n, IoStatus& st) -> bool {
        size_t got = 0;
        while (got < n) {
            const size_t r = read_some(std::span(buf, n).subspan(got).data(), n - got, st);
            if (r == 0) {
                if (got > 0 && st == IoStatus::Timeout) {
                    st = IoStatus::Closed;
                }
                return false;
            }
            got += r;
        }
        return true;
    }

    auto read_header(IoStatus& st) -> std::optional<Header> {
        frame_deadline_ = std::chrono::steady_clock::time_point::max();
        std::array<char, 2> head{};
        if (!read_exact(head.data(), head.size(), st)) {
            return std::nullopt;
        }
        const auto b0 = static_cast<uint8_t>(head.at(0));
        const auto b1 = static_cast<uint8_t>(head.at(1));
        if ((b0 & 0x30) != 0) {
            fail(CloseCode::Protocol, "reserved bits set");
        }
        const bool rsv1 = (b0 & 0x40) != 0;
        if (rsv1 && !deflate_) {
            fail(CloseCode::Protocol, "RSV1 without permessage-deflate");
        }
        if ((b1 & 0x80) == 0) {
            fail(CloseCode::Protocol, "client frame not masked");
        }

        const uint8_t raw_op = b0 & 0x0F;
        if ((raw_op >= 0x3 && raw_op <= 0x7) || raw_op >= 0xB) {
            fail(CloseCode::Protocol, "reserved opcode");
        }
        Header h;
        h.fin = (b0 & 0x80) != 0;
        h.op = static_cast<Opcode>(raw_op);
        const bool control = (raw_op & 0x08) != 0;

        // RFC 6455 §5.2: the smallest length encoding is required, and the 64-bit high bit must be 0.
        const uint8_t len_marker = b1 & 0x7F;
        uint64_t len = len_marker;
        if (len_marker == 126) {
            std::array<char, 2> ext{};
            if (!read_exact(ext.data(), ext.size(), st)) {
                return fail_mid_frame<Header>(st);
            }
            len = (static_cast<uint64_t>(static_cast<uint8_t>(ext.at(0))) << 8) | static_cast<uint8_t>(ext.at(1));
            if (len < 126) {
                fail(CloseCode::Protocol, "non-minimal payload length");
            }
        } else if (len_marker == 127) {
            std::array<char, 8> ext{};
            if (!read_exact(ext.data(), ext.size(), st)) {
                return fail_mid_frame<Header>(st);
            }
            if ((static_cast<uint8_t>(ext.at(0)) & 0x80) != 0) {
                fail(CloseCode::Protocol, "payload length high bit set");
            }
            len = std::ranges::fold_left(ext, uint64_t{0}, [](uint64_t acc, char c) -> uint64_t {
                return (acc << 8) | static_cast<uint8_t>(c);
            });
            if (len <= 0xFFFF) {
                fail(CloseCode::Protocol, "non-minimal payload length");
            }
        }
        if (control && (!h.fin || len > 125 || rsv1)) {
            fail(CloseCode::Protocol, "invalid control frame");
        }
        if (len > k_max_message) {
            fail(CloseCode::TooBig, "frame too large");
        }
        h.len = len;
        h.rsv1 = rsv1;

        if (!read_exact(h.mask.data(), h.mask.size(), st)) {
            return fail_mid_frame<Header>(st);
        }
        return h;
    }

    // Starts a new raw deflate stream, keeping the window: the sender may refer back across a final block.
    void restart_inflate() {
        std::array<unsigned char, 32768> window{};
        uInt len = 0;
        if (inflateGetDictionary(&zin_, window.data(), &len) != Z_OK || inflateReset(&zin_) != Z_OK ||
            (len > 0 && inflateSetDictionary(&zin_, window.data(), len) != Z_OK)) {
            fail(CloseCode::InvalidData, "permessage-deflate reset failed");
        }
    }

    // Reads and unmasks a payload in pieces; on_bytes sees each piece before the rest of the frame arrives.
    template<typename OnBytes>
    auto read_payload(const Header& h, IoStatus& st, OnBytes on_bytes) -> bool {
        uint64_t done = 0;
        while (done < h.len) {
            const auto want = static_cast<size_t>(std::min<uint64_t>(rx_buf_.size(), h.len - done));
            const size_t got = read_some(rx_buf_.data(), want, st);
            if (got == 0) {
                if (st == IoStatus::Timeout) {
                    st = IoStatus::Closed; // a dead peer mid-frame, not an idle one
                }
                return false;
            }
            detail::unmask_bytes(rx_buf_.data(), got, h.mask, done);
            on_bytes(std::string_view(rx_buf_.data(), got));
            done += got;
        }
        return true;
    }

    // Control frames are at most 125 bytes, so they can be held whole.
    auto read_control(const Header& h, IoStatus& st) -> std::optional<std::string> {
        std::string out;
        if (!read_payload(h, st, [&](std::string_view bytes) -> void { out.append(bytes); })) {
            return std::nullopt;
        }
        return out;
    }

    // A timeout after the frame has started is a dead peer, not an idle one.
    template<typename T>
    static auto fail_mid_frame(IoStatus& st) -> std::optional<T> {
        if (st == IoStatus::Timeout) {
            st = IoStatus::Closed;
        }
        return std::nullopt;
    }

    auto write(Opcode op, std::string_view payload) -> bool {
        const std::scoped_lock lock(write_mu_);
        if (!open_.load()) {
            return false;
        }
        if (deflate_ && (op == Opcode::Text || op == Opcode::Binary)) {
            const std::string compressed = compress(payload);
            return send_frame(op, compressed, true, true);
        }
        return send_frame(op, payload, true, false);
    }

    // Caller holds write_mu_. RFC 7692 §7.2.1: a sync flush, with its 00 00 FF FF tail removed.
    auto compress(std::string_view in) -> std::string {
        if (in.size() > std::numeric_limits<uInt>::max()) {
            throw Error("zlib deflate input too large");
        }
        if (server_no_ctx_) {
            deflateReset(&zout_);
        }
        zout_.next_in = c_api::zlib_input(in);
        zout_.avail_in = static_cast<uInt>(in.size());
        std::string out;
        std::array<unsigned char, 16384> buf{};
        for (bool more = true; more; more = zout_.avail_out == 0) {
            zout_.next_out = buf.data();
            zout_.avail_out = static_cast<uInt>(buf.size());
            const int rc = deflate(&zout_, Z_SYNC_FLUSH);
            if (rc != Z_OK && rc != Z_BUF_ERROR) {
                throw Error("zlib deflate failed");
            }
            out.append(c_api::chars(std::span<const unsigned char>(buf)).substr(0, buf.size() - zout_.avail_out));
        }
        constexpr std::string_view kTail("\0\0\xff\xff", 4);
        if (out.size() >= kTail.size() && out.ends_with(kTail)) {
            out.resize(out.size() - kTail.size());
        }
        if (out.empty()) {
            // zlib writes nothing for a second flush in a row, but the peer needs the header byte of the
            // empty block that its 00 00 FF FF completes (RFC 7692 §7.2.3.6).
            out.push_back('\0');
        }
        return out;
    }

    // Caller holds write_mu_. Writes header + payload via writev without copying the payload.
    auto send_frame(Opcode op, std::string_view payload, bool fin = true, bool rsv1 = false) -> bool {
        std::array<char, 10> hdr{};
        size_t hlen = 0;
        hdr[hlen++] = static_cast<char>((fin ? 0x80U : 0U) | (rsv1 ? 0x40U : 0U) | static_cast<unsigned>(op));
        const size_t n = payload.size();
        if (n < 126) {
            hdr[hlen++] = static_cast<char>(n);
        } else if (n <= 0xFFFF) {
            hdr[hlen++] = static_cast<char>(126);
            hdr[hlen++] = static_cast<char>((n >> 8) & 0xFF);
            hdr[hlen++] = static_cast<char>(n & 0xFF);
        } else {
            hdr[hlen++] = static_cast<char>(127);
            for (int shift = 56; shift >= 0; shift -= 8) {
                hdr[hlen++] = static_cast<char>((static_cast<uint64_t>(n) >> shift) & 0xFF);
            }
        }
        return write_all(std::string_view(hdr.data(), hlen), payload);
    }

    // Caller holds write_mu_.
    auto send_all(std::string_view bytes) -> bool {
        return write_all(bytes, {});
    }

    // Caller holds write_mu_. The whole write shares one time limit: SO_SNDTIMEO alone starts again whenever a
    // slow peer takes a few bytes, which would hold the lock for as long as the peer likes.
    auto write_all(std::string_view head, std::string_view body) -> bool {
        std::optional<std::chrono::steady_clock::time_point> deadline;
        while (!head.empty() || !body.empty()) {
            std::array<iovec, 2> iov = {c_api::iov_of(head), c_api::iov_of(body)};
            msghdr msg{};
            msg.msg_iov = iov.data();
            msg.msg_iovlen = 2;
            const ssize_t r = ::sendmsg(fd_, &msg, 0);
            if (r > 0) {
                const auto n = static_cast<size_t>(r);
                const size_t from_head = std::min(n, head.size());
                head.remove_prefix(from_head);
                body.remove_prefix(n - from_head);
                continue;
            }
            if (r < 0 && errno == EINTR) {
                continue;
            }
            if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) && wait_writable(deadline)) {
                continue;
            }
            // A partial frame can't be resumed; shutting down lets the peer see EOF, not garbage.
            open_ = false;
            ::shutdown(fd_, SHUT_RDWR);
            return false;
        }
        return true;
    }

    // False once the socket's send timeout has passed since the first wait of this write.
    auto wait_writable(std::optional<std::chrono::steady_clock::time_point>& deadline) const -> bool {
        const auto now = std::chrono::steady_clock::now();
        if (!deadline) {
            timeval tv{};
            socklen_t len = sizeof(tv);
            (void)::getsockopt(fd_, SOL_SOCKET, SO_SNDTIMEO, &tv, &len);
            deadline = now + std::chrono::seconds(tv.tv_sec) + std::chrono::microseconds(tv.tv_usec);
        }
        const auto left = std::chrono::ceil<std::chrono::milliseconds>(*deadline - now).count();
        return left > 0 && wait_for(POLLOUT, static_cast<int>(left));
    }

    // False when nothing happened on the socket in that time (-1: no limit).
    [[nodiscard]] auto wait_for(short events, int timeout_ms) const -> bool {
        pollfd p{.fd = fd_, .events = events, .revents = 0};
        const int rc = ::poll(&p, 1, timeout_ms);
        return rc > 0 || (rc < 0 && errno == EINTR);
    }

    int fd_;
    int idle_timeout_ms_; // -1: none
    Slot slot_;
    bool deflate_ = false;
    bool server_no_ctx_ = false; // we reset our compressor after each message
    z_stream zin_{};
    z_stream zout_{};
    std::string inbuf_; // bytes read with the upgrade request, served before the socket
    size_t inbuf_pos_ = 0;
    std::array<char, 16384> rx_buf_{};
    std::chrono::steady_clock::time_point frame_deadline_;
    std::atomic<bool> open_{true};
    std::mutex write_mu_;
};

} // namespace web::ws
