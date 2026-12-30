#pragma once
// Writing JSON. json::quote escapes one string; json::Writer builds a document and places the commas.
//   json::Writer w;
//   w.object().key("id").value(7).key("tags").array().value("a").value("b").end().end();
//   w.str() == R"({"id":7,"tags":["a","b"]})"

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <cmath>
#include <concepts>
#include <cstdint>
#include <cstring>
#include <format>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#if defined(__ARM_NEON) || defined(__aarch64__)
#include <arm_neon.h>
#endif

namespace revet::json {

// NOLINTBEGIN(cppcoreguidelines-pro-bounds-pointer-arithmetic,cppcoreguidelines-pro-type-reinterpret-cast,cppcoreguidelines-pro-bounds-avoid-unchecked-container-access,cppcoreguidelines-pro-bounds-constant-array-index)
inline void append_quoted(std::string& out, std::string_view s) {
    struct JsonEsc {
        std::array<char, 8> bytes{};
        std::uint8_t len = 1;
    };
    static constexpr std::array<JsonEsc, 256> kJsonEsc = [] constexpr -> std::array<JsonEsc, 256> {
        static constexpr std::array<char, 16> kHex = {'0', '1', '2', '3', '4', '5', '6', '7',
                                                      '8', '9', 'a', 'b', 'c', 'd', 'e', 'f'};
        std::array<JsonEsc, 256> t{};
        for (unsigned c = 0; c < 256; ++c) {
            if (c < 0x20U) {
                t[c].bytes = {'\\', 'u', '0', '0', kHex[(c >> 4U) & 0x0FU], kHex[c & 0x0FU], 0, 0};
                t[c].len = 6;
            } else {
                t[c].bytes[0] = static_cast<char>(c);
                t[c].len = 1;
            }
        }
        const auto set = [&](unsigned c, std::string_view r) -> void {
            t[c].len = static_cast<std::uint8_t>(r.size());
            for (std::size_t k = 0; k < r.size(); ++k) {
                t[c].bytes[k] = r[k];
            }
        };
        set('"', "\\\"");
        set('\\', "\\\\");
        set('\n', "\\n");
        set('\r', "\\r");
        set('\t', "\\t");
        set('\b', "\\b");
        set('\f', "\\f");
        set('<', "\\u003c");
        return t;
    }();
    const auto emit_esc = [](char* dst, char ch) noexcept -> char* {
        const auto& e = kJsonEsc[static_cast<unsigned char>(ch)];
        std::memcpy(dst, e.bytes.data(), 8);
        return dst + e.len;
    };

    // Every byte can grow to six, so the room is reserved a piece at a time: a long string
    // goes through the same vector path as a short one without reserving six times its size.
    constexpr std::size_t k_piece = 8192;
    const auto append_piece = [&](const char* const data, const std::size_t n, const bool first,
                                  const bool last) -> void {
        const std::size_t base = out.size();
        const std::size_t needed = base + (n * 6) + 10;
        if (base > 0 && needed > out.capacity()) {
            out.reserve(std::max({needed, std::size_t{256}, out.capacity() * 2}));
        }
        out.resize_and_overwrite(needed, [&](char* buf, size_t /*cap*/) noexcept -> size_t {
            char* dst = buf + base;
            if (first) {
                *dst++ = '"';
            }
            std::size_t i = 0;

#if defined(__ARM_NEON) || defined(__aarch64__)
            const uint8x16_t v_sp = vdupq_n_u8(0x20);
            const uint8x16_t v_quot = vdupq_n_u8('"');
            const uint8x16_t v_bs = vdupq_n_u8('\\');
            const uint8x16_t v_lt = vdupq_n_u8('<');
            const auto match16 = [&](uint8x16_t v) noexcept -> uint8x16_t {
                const uint8x16_t m0 = vorrq_u8(vcltq_u8(v, v_sp), vceqq_u8(v, v_quot));
                const uint8x16_t m1 = vorrq_u8(vceqq_u8(v, v_bs), vceqq_u8(v, v_lt));
                return vorrq_u8(m0, m1);
            };

            while (i + 32 <= n) {
                const uint8x16_t v0 = vld1q_u8(reinterpret_cast<const uint8_t*>(data + i));
                const uint8x16_t v1 = vld1q_u8(reinterpret_cast<const uint8_t*>(data + i + 16));
                const uint8x16_t m0 = match16(v0);
                const uint8x16_t m1 = match16(v1);
                if (vmaxvq_u8(vorrq_u8(m0, m1)) == 0) {
                    vst1q_u8(reinterpret_cast<uint8_t*>(dst), v0);
                    vst1q_u8(reinterpret_cast<uint8_t*>(dst + 16), v1);
                    dst += 32;
                    i += 32;
                    continue;
                }
                const auto drain16 = [&](uint8x16_t v, uint8x16_t m, const char* src) noexcept -> void {
                    const uint8x8_t narrowed = vshrn_n_u16(vreinterpretq_u16_u8(m), 4);
                    uint64_t bits = vget_lane_u64(vreinterpret_u64_u8(narrowed), 0);
                    if (bits == 0) {
                        vst1q_u8(reinterpret_cast<uint8_t*>(dst), v);
                        dst += 16;
                        return;
                    }
                    std::size_t cur = 0;
                    while (bits != 0) {
                        const std::size_t lane = static_cast<std::size_t>(std::countr_zero(bits)) >> 2U;
                        const std::size_t span = lane - cur;
                        if (span > 0) {
                            std::memcpy(dst, src + cur, span);
                            dst += span;
                        }
                        dst = emit_esc(dst, src[lane]);
                        cur = lane + 1;
                        bits &= ~(0xFULL << (lane << 2U));
                    }
                    if (cur < 16) {
                        const std::size_t tail = 16 - cur;
                        std::memcpy(dst, src + cur, tail);
                        dst += tail;
                    }
                };
                drain16(v0, m0, data + i);
                drain16(v1, m1, data + i + 16);
                i += 32;
            }
            while (i + 16 <= n) {
                const uint8x16_t v = vld1q_u8(reinterpret_cast<const uint8_t*>(data + i));
                const uint8x16_t m = match16(v);
                if (vmaxvq_u8(m) == 0) {
                    vst1q_u8(reinterpret_cast<uint8_t*>(dst), v);
                    dst += 16;
                    i += 16;
                    continue;
                }
                const uint8x8_t narrowed = vshrn_n_u16(vreinterpretq_u16_u8(m), 4);
                uint64_t bits = vget_lane_u64(vreinterpret_u64_u8(narrowed), 0);
                std::size_t cur = 0;
                while (bits != 0) {
                    const std::size_t lane = static_cast<std::size_t>(std::countr_zero(bits)) >> 2U;
                    while (cur < lane) {
                        *dst++ = data[i + cur++];
                    }
                    dst = emit_esc(dst, data[i + lane]);
                    cur = lane + 1;
                    bits &= ~(0xFULL << (lane << 2U));
                }
                while (cur < 16) {
                    *dst++ = data[i + cur++];
                }
                i += 16;
            }
            // Under 16 bytes left, which is all of most keys and short values: two loads
            // that overlap, stored the same way, when nothing in them needs escaping.
            const auto clean8 = [&](std::uint64_t bytes) noexcept -> bool {
                const uint8x8_t v = vcreate_u8(bytes);
                const uint8x8_t m0 = vorr_u8(vclt_u8(v, vdup_n_u8(0x20)), vceq_u8(v, vdup_n_u8('"')));
                const uint8x8_t m1 = vorr_u8(vceq_u8(v, vdup_n_u8('\\')), vceq_u8(v, vdup_n_u8('<')));
                return vget_lane_u64(vreinterpret_u64_u8(vorr_u8(m0, m1)), 0) == 0;
            };
            if (const std::size_t left = n - i; left >= 8) {
                std::uint64_t head = 0;
                std::uint64_t tail = 0;
                std::memcpy(&head, data + i, 8);
                std::memcpy(&tail, data + n - 8, 8);
                if (clean8(head) && clean8(tail)) {
                    std::memcpy(dst, &head, 8);
                    std::memcpy(dst + left - 8, &tail, 8);
                    dst += left;
                    i = n;
                }
            } else if (left >= 4) {
                std::uint32_t head = 0;
                std::uint32_t tail = 0;
                std::memcpy(&head, data + i, 4);
                std::memcpy(&tail, data + n - 4, 4);
                // The spare lanes hold 'a', which never needs escaping.
                if (clean8(head | (static_cast<std::uint64_t>(tail) << 32U))) {
                    std::memcpy(dst, &head, 4);
                    std::memcpy(dst + left - 4, &tail, 4);
                    dst += left;
                    i = n;
                }
            }
#endif
            for (; i < n; ++i) {
                const char ch = data[i];
                const auto u = static_cast<unsigned char>(ch);
                if (u < 0x20U || ch == '"' || ch == '\\' || ch == '<') {
                    dst = emit_esc(dst, ch);
                } else {
                    *dst++ = ch;
                }
            }
            if (last) {
                *dst++ = '"';
            }
            return static_cast<size_t>(dst - buf);
        });
    };

    const char* const all = s.data();
    const std::size_t total = s.size();

    static constexpr std::array<std::uint8_t, 256> kNeedsEsc = [] constexpr -> std::array<std::uint8_t, 256> {
        std::array<std::uint8_t, 256> t{};
        for (unsigned c = 0; c < 0x20U; ++c) {
            t[c] = 1;
        }
        t[static_cast<unsigned>('"')] = 1;
        t[static_cast<unsigned>('\\')] = 1;
        t[static_cast<unsigned>('<')] = 1;
        return t;
    }();

    // Fast path for clean strings (the common case): avoid 6x worst-case over-allocation and keep
    // short quoted strings inside libc++'s 22-byte SSO buffer.
    const auto find_first_special = [](const char* data, std::size_t n) noexcept -> std::size_t {
        std::size_t i = 0;
#if defined(__ARM_NEON) || defined(__aarch64__)
        if (n >= 16) {
            const uint8x16_t v_sp = vdupq_n_u8(0x20);
            const uint8x16_t v_quot = vdupq_n_u8('"');
            const uint8x16_t v_bs = vdupq_n_u8('\\');
            const uint8x16_t v_lt = vdupq_n_u8('<');
            const auto match16 = [&](uint8x16_t v) noexcept -> uint8x16_t {
                const uint8x16_t m0 = vorrq_u8(vcltq_u8(v, v_sp), vceqq_u8(v, v_quot));
                const uint8x16_t m1 = vorrq_u8(vceqq_u8(v, v_bs), vceqq_u8(v, v_lt));
                return vorrq_u8(m0, m1);
            };
            while (i + 32 <= n) {
                const uint8x16_t m0 = match16(vld1q_u8(reinterpret_cast<const uint8_t*>(data + i)));
                const uint8x16_t m1 = match16(vld1q_u8(reinterpret_cast<const uint8_t*>(data + i + 16)));
                if (vmaxvq_u8(vorrq_u8(m0, m1)) != 0) {
                    break;
                }
                i += 32;
            }
            while (i + 16 <= n) {
                if (vmaxvq_u8(match16(vld1q_u8(reinterpret_cast<const uint8_t*>(data + i)))) != 0) {
                    break;
                }
                i += 16;
            }
        }
#endif
        while (i < n) {
            if (kNeedsEsc[static_cast<unsigned char>(data[i])] != 0) {
                return i;
            }
            ++i;
        }
        return n;
    };

    const std::size_t first_special = find_first_special(all, total);
    if (first_special == total) {
        const std::size_t base = out.size();
        const std::size_t need = base + total + 2;
        if (base > 0 && need > out.capacity()) {
            out.reserve(std::max({need, std::size_t{256}, out.capacity() * 2}));
        }
        out.resize_and_overwrite(need, [&](char* buf, size_t /*cap*/) noexcept -> size_t {
            char* dst = buf + base;
            *dst++ = '"';
            if (total > 0) {
                std::memcpy(dst, all, total);
                dst += total;
            }
            *dst++ = '"';
            return static_cast<size_t>(dst - buf);
        });
        return;
    }

    if (total > k_piece) {
        out.reserve(out.size() + total + (total / 8) + 2);
    }
    if (first_special > 0) {
        out.push_back('"');
        out.append(all, first_special);
        std::size_t done = first_special;
        while (done < total) {
            const std::size_t piece = std::min(k_piece, total - done);
            // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
            append_piece(all + done, piece, false, done + piece == total);
            done += piece;
        }
        return;
    }
    // The first piece always runs, so an empty string still gets its quotes.
    std::size_t done = std::min(k_piece, total);
    append_piece(all, done, true, done == total);
    while (done < total) {
        const std::size_t piece = std::min(k_piece, total - done);
        // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
        append_piece(all + done, piece, false, done + piece == total);
        done += piece;
    }
}
// NOLINTEND(cppcoreguidelines-pro-bounds-pointer-arithmetic,cppcoreguidelines-pro-type-reinterpret-cast,cppcoreguidelines-pro-bounds-avoid-unchecked-container-access,cppcoreguidelines-pro-bounds-constant-array-index)

// "a\"b" -> "\"a\\\"b\"" (with the surrounding quotes)
inline auto quote(std::string_view s) -> std::string {
    std::string out;
    out.reserve(s.size() + 2);
    append_quoted(out, s);
    return out;
}

inline void append_number(std::string& out, double v) {
    if (!std::isfinite(v)) {
        out.append("null");
        return;
    }
    std::array<char, 64> buf{};
    const auto [ptr, ec] = std::to_chars(buf.data(), buf.data() + buf.size(), v);
    if (ec == std::errc{}) {
        out.append(buf.data(), static_cast<std::size_t>(ptr - buf.data()));
    } else {
        out += std::format("{}", v);
    }
}

// Shortest round-trip text for a number; NaN and infinity become null (JSON has neither).
inline auto number(double v) -> std::string {
    std::string out;
    append_number(out, v);
    return out;
}

class Writer {
public:
    void reserve(std::size_t n) {
        out_.reserve(n);
    }
    auto object() -> Writer& {
        before_value();
        out_ += '{';
        push_level({.object = true});
        return *this;
    }
    auto array() -> Writer& {
        before_value();
        out_ += '[';
        push_level({.object = false});
        return *this;
    }
    // Closes the innermost object or array.
    auto end() -> Writer& {
        if (depth_ == 0) {
            throw std::logic_error("json::Writer: end() with nothing open");
        }
        out_ += top_level().object ? '}' : ']';
        pop_level();
        return *this;
    }
    auto key(std::string_view k) -> Writer& {
        if (depth_ == 0) {
            throw std::logic_error("json::Writer: key() outside an object");
        }
        auto& top = top_level();
        if (!top.object || top.after_key) {
            throw std::logic_error("json::Writer: key() outside an object");
        }
        const bool comma = (top.count++ > 0);
        // Fast path for short clean ASCII keys (the 99% case): single write for [,]+"key":
        if (k.size() < 32) {
            bool clean = true;
            for (const char ch : k) {
                const auto u = static_cast<unsigned char>(ch);
                if (u < 0x20U || u == '"' || u == '\\' || u == '<') {
                    clean = false;
                    break;
                }
            }
            if (clean) {
                const std::size_t base = out_.size();
                const std::size_t add = (comma ? 1U : 0U) + k.size() + 3U;
                const std::size_t need = base + add;
                if (need > out_.capacity()) {
                    out_.reserve(std::max({need, std::size_t{256}, out_.capacity() * 2}));
                }
                out_.resize_and_overwrite(need, [&](char* buf, std::size_t /*cap*/) noexcept -> std::size_t {
                    // NOLINTBEGIN(cppcoreguidelines-pro-bounds-pointer-arithmetic)
                    char* dst = buf + base;
                    if (comma) {
                        *dst++ = ',';
                    }
                    *dst++ = '"';
                    if (!k.empty()) {
                        std::memcpy(dst, k.data(), k.size());
                        dst += k.size();
                    }
                    *dst++ = '"';
                    *dst++ = ':';
                    // NOLINTEND(cppcoreguidelines-pro-bounds-pointer-arithmetic)
                    return need;
                });
                top.after_key = true;
                return *this;
            }
        }
        if (comma) {
            out_ += ',';
        }
        append_quoted(out_, k);
        out_ += ':';
        top.after_key = true;
        return *this;
    }

    auto value(std::string_view s) -> Writer& {
        before_value();
        append_quoted(out_, s);
        return *this;
    }
    auto value(const char* s) -> Writer& {
        return s == nullptr ? raw("null") : value(std::string_view(s));
    }
    auto value(const std::string& s) -> Writer& {
        return value(std::string_view(s));
    }
    auto value(char c) -> Writer& {
        return value(std::string_view(&c, 1));
    }
    auto value(bool b) -> Writer& {
        return raw(b ? "true" : "false");
    }
    template<std::integral T>
        requires(!std::is_same_v<T, bool>) && (!std::is_same_v<T, char>)
    auto value(T v) -> Writer& {
        before_value();
        std::array<char, 32> buf{};
        const auto [ptr, ec] = std::to_chars(buf.data(), buf.data() + buf.size(), v);
        if (ec == std::errc{}) {
            out_.append(buf.data(), static_cast<std::size_t>(ptr - buf.data()));
        }
        return *this;
    }
    template<std::floating_point T>
    auto value(T v) -> Writer& {
        before_value();
        append_number(out_, static_cast<double>(v));
        return *this;
    }
    auto value(std::nullopt_t /*unused*/) -> Writer& {
        return raw("null");
    }
    template<typename T>
    auto value(const std::optional<T>& v) -> Writer& {
        return v ? value(*v) : raw("null");
    }
    // Inserts already-serialized JSON as one value.
    auto raw(std::string_view json) -> Writer& {
        before_value();
        out_ += json;
        return *this;
    }
    // key(k).value(v) in one call.
    template<typename T>
    auto field(std::string_view k, const T& v) -> Writer& {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-array-to-pointer-decay,hicpp-no-array-decay)
        return key(k).value(v);
    }

    [[nodiscard]] auto str() const& -> const std::string& {
        return out_;
    }
    [[nodiscard]] auto str() && -> std::string {
        return std::move(out_);
    }

private:
    struct Level {
        bool object = false;
        int count = 0;
        bool after_key = false;
    };

    static constexpr std::size_t kInlineDepth = 16;

    void push_level(Level lv) {
        if (depth_ < kInlineDepth) {
            // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-constant-array-index)
            inline_stack_[depth_] = lv;
        } else {
            spill_stack_.push_back(lv);
        }
        ++depth_;
    }

    void pop_level() noexcept {
        --depth_;
        if (depth_ >= kInlineDepth) {
            spill_stack_.pop_back();
        }
    }

    auto top_level() noexcept -> Level& {
        if (depth_ <= kInlineDepth) {
            // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-constant-array-index)
            return inline_stack_[depth_ - 1];
        }
        return spill_stack_.back();
    }

    void before_value() {
        if (depth_ == 0) {
            if (!out_.empty()) {
                throw std::logic_error("json::Writer: more than one top-level value");
            }
            return;
        }
        auto& top = top_level();
        if (top.object) {
            if (!top.after_key) {
                throw std::logic_error("json::Writer: value in an object needs a key() first");
            }
            top.after_key = false;
        } else if (top.count++ > 0) {
            out_ += ',';
        }
    }

    std::string out_;
    std::array<Level, kInlineDepth> inline_stack_{};
    std::size_t depth_ = 0;
    std::vector<Level> spill_stack_;
};

} // namespace revet::json
