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
#elif defined(__AVX2__)
#include <immintrin.h>
#elif defined(__SSE2__)
#include <emmintrin.h>
#endif

namespace revet::json {

// NOLINTBEGIN(cppcoreguidelines-pro-bounds-pointer-arithmetic,cppcoreguidelines-pro-type-reinterpret-cast,cppcoreguidelines-pro-bounds-avoid-unchecked-container-access,cppcoreguidelines-pro-bounds-constant-array-index)
inline void append_quoted(std::string& out, std::string_view s) {
    const char* const data = s.data();
    const std::size_t n = s.size();
    const std::size_t base = out.size();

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

    if (n <= 8192) {
        const std::size_t needed = base + (n * 6) + 10;
        if (base > 0 && needed > out.capacity()) {
            out.reserve(std::max(needed, std::max<std::size_t>(256, out.capacity() * 2)));
        }
        out.resize_and_overwrite(needed, [&](char* buf, size_t /*cap*/) noexcept -> size_t {
            char* dst = buf + base;
            *dst++ = '"';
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
            *dst++ = '"';
            return static_cast<size_t>(dst - buf);
        });
        return;
    }

    out.reserve(base + n + 2);
    out += '"';
    for (std::size_t i = 0; i < n; ++i) {
        const char ch = data[i];
        const auto u = static_cast<unsigned char>(ch);
        if (u < 0x20U || ch == '"' || ch == '\\' || ch == '<') {
            std::array<char, 6> tmp{};
            const char* end = emit_esc(tmp.data(), ch);
            out.append(tmp.data(), static_cast<std::size_t>(end - tmp.data()));
        } else {
            out += ch;
        }
    }
    out += '"';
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
    if (!std::isfinite(v)) {
        return "null";
    }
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
        if (top.count++ > 0) {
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
