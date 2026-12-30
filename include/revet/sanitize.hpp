#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cctype>
#include <charconv>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>

#if defined(__ARM_NEON) || defined(__aarch64__)
#include <arm_neon.h>
#elifdef __AVX2__
#include <immintrin.h>
#elifdef __SSE2__
#include <emmintrin.h>
#endif

// NOLINTBEGIN(cppcoreguidelines-pro-bounds-pointer-arithmetic,cppcoreguidelines-pro-type-reinterpret-cast,cppcoreguidelines-pro-bounds-avoid-unchecked-container-access,cppcoreguidelines-pro-bounds-constant-array-index,bugprone-signed-bitwise,bugprone-signed-char-misuse,cert-str34-c)
namespace sanitize {

namespace detail {

#if defined(__ARM_NEON) || defined(__aarch64__)
inline auto neon_first_nonzero(uint8x16_t mask) noexcept -> unsigned {
    const uint8x8_t narrowed = vshrn_n_u16(vreinterpretq_u16_u8(mask), 4);
    const uint64_t bits = vget_lane_u64(vreinterpret_u64_u8(narrowed), 0);
    return static_cast<unsigned>(std::countr_zero(bits)) >> 2U;
}
#endif

// Finds the first index >= pos containing any of & < > " ', or npos.
inline auto find_first_html_special_simd(std::string_view s, size_t pos) noexcept -> size_t {
    const char* const data = s.data();
    const size_t n = s.size();
    size_t i = pos;

#if defined(__ARM_NEON) || defined(__aarch64__)
    if (i + 16 <= n) {
        const uint8x16_t v_amp = vdupq_n_u8('&');
        const uint8x16_t v_lt = vdupq_n_u8('<');
        const uint8x16_t v_gt = vdupq_n_u8('>');
        const uint8x16_t v_quot = vdupq_n_u8('"');
        const uint8x16_t v_apos = vdupq_n_u8('\'');

        const auto match16 = [&](const char* p) noexcept -> uint8x16_t {
            const uint8x16_t v = vld1q_u8(reinterpret_cast<const uint8_t*>(p));
            const uint8x16_t m0 = vorrq_u8(vceqq_u8(v, v_amp), vceqq_u8(v, v_lt));
            const uint8x16_t m1 = vorrq_u8(vceqq_u8(v, v_gt), vceqq_u8(v, v_quot));
            return vorrq_u8(vorrq_u8(m0, m1), vceqq_u8(v, v_apos));
        };

        while (i + 32 <= n) {
            const uint8x16_t h0 = match16(data + i);
            const uint8x16_t h1 = match16(data + i + 16);
            if (vmaxvq_u8(vorrq_u8(h0, h1)) == 0) {
                i += 32;
                continue;
            }
            if (vmaxvq_u8(h0) != 0) {
                return i + neon_first_nonzero(h0);
            }
            return i + 16 + neon_first_nonzero(h1);
        }
        if (i + 16 <= n) {
            const uint8x16_t h0 = match16(data + i);
            if (vmaxvq_u8(h0) != 0) {
                return i + neon_first_nonzero(h0);
            }
            i += 16;
        }
    }
#elifdef __AVX2__
    const __m256i v_amp = _mm256_set1_epi8('&');
    const __m256i v_lt = _mm256_set1_epi8('<');
    const __m256i v_gt = _mm256_set1_epi8('>');
    const __m256i v_quot = _mm256_set1_epi8('"');
    const __m256i v_apos = _mm256_set1_epi8('\'');
    while (i + 32 <= n) {
        const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + i));
        const __m256i m0 = _mm256_or_si256(_mm256_cmpeq_epi8(v, v_amp), _mm256_cmpeq_epi8(v, v_lt));
        const __m256i m1 = _mm256_or_si256(_mm256_cmpeq_epi8(v, v_gt), _mm256_cmpeq_epi8(v, v_quot));
        const __m256i m = _mm256_or_si256(_mm256_or_si256(m0, m1), _mm256_cmpeq_epi8(v, v_apos));
        const unsigned mask = static_cast<unsigned>(_mm256_movemask_epi8(m));
        if (mask != 0) {
            return i + static_cast<size_t>(std::countr_zero(mask));
        }
        i += 32;
    }
#elifdef __SSE2__
    const __m128i v_amp = _mm_set1_epi8('&');
    const __m128i v_lt = _mm_set1_epi8('<');
    const __m128i v_gt = _mm_set1_epi8('>');
    const __m128i v_quot = _mm_set1_epi8('"');
    const __m128i v_apos = _mm_set1_epi8('\'');
    while (i + 16 <= n) {
        const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(data + i));
        const __m128i m0 = _mm_or_si128(_mm_cmpeq_epi8(v, v_amp), _mm_cmpeq_epi8(v, v_lt));
        const __m128i m1 = _mm_or_si128(_mm_cmpeq_epi8(v, v_gt), _mm_cmpeq_epi8(v, v_quot));
        const __m128i m = _mm_or_si128(_mm_or_si128(m0, m1), _mm_cmpeq_epi8(v, v_apos));
        const unsigned mask = static_cast<unsigned>(_mm_movemask_epi8(m));
        if (mask != 0) {
            return i + static_cast<size_t>(std::countr_zero(mask));
        }
        i += 16;
    }
#endif

    static constexpr std::uint64_t kHtmlSpecialMask =
        (1ULL << '&') | (1ULL << '<') | (1ULL << '>') | (1ULL << '"') | (1ULL << '\'');
    for (; i < n; ++i) {
        const auto u = static_cast<unsigned char>(data[i]);
        if (u < 64U && ((kHtmlSpecialMask >> u) & 1ULL) != 0) {
            return i;
        }
    }
    return std::string_view::npos;
}

constexpr std::array<std::uint8_t, 256> kUnreserved = [] constexpr -> std::array<std::uint8_t, 256> {
    std::array<std::uint8_t, 256> t{};
    for (unsigned c = '0'; c <= '9'; ++c) {
        t[c] = 1;
    }
    for (unsigned c = 'A'; c <= 'Z'; ++c) {
        t[c] = 1;
    }
    for (unsigned c = 'a'; c <= 'z'; ++c) {
        t[c] = 1;
    }
    t[static_cast<unsigned>('-')] = 1;
    t[static_cast<unsigned>('.')] = 1;
    t[static_cast<unsigned>('_')] = 1;
    t[static_cast<unsigned>('~')] = 1;
    return t;
}();

constexpr std::array<std::int8_t, 256> kHexVal = [] constexpr -> std::array<std::int8_t, 256> {
    std::array<std::int8_t, 256> t{};
    t.fill(-1);
    for (unsigned c = '0'; c <= '9'; ++c) {
        t[c] = static_cast<std::int8_t>(c - '0');
    }
    for (unsigned c = 'A'; c <= 'F'; ++c) {
        t[c] = static_cast<std::int8_t>(c - 'A' + 10);
    }
    for (unsigned c = 'a'; c <= 'f'; ++c) {
        t[c] = static_cast<std::int8_t>(c - 'a' + 10);
    }
    return t;
}();

constexpr std::array<std::int8_t, 256> kB64Decode = [] constexpr -> std::array<std::int8_t, 256> {
    std::array<std::int8_t, 256> t{};
    t.fill(-1);
    for (unsigned i = 0; i < 26; ++i) {
        t['A' + i] = static_cast<std::int8_t>(i);
        t['a' + i] = static_cast<std::int8_t>(i + 26);
    }
    for (unsigned i = 0; i < 10; ++i) {
        t['0' + i] = static_cast<std::int8_t>(i + 52);
    }
    t[static_cast<unsigned>('+')] = 62;
    t[static_cast<unsigned>('/')] = 63;
    return t;
}();

} // namespace detail

inline void append_html_escaped_simd(std::string& out, std::string_view s) {
    const size_t first = detail::find_first_html_special_simd(s, 0);
    if (first == std::string_view::npos) {
        out.append(s.data(), s.size());
        return;
    }
    if (first > 0) {
        out.append(s.data(), first);
    }
    const char* const data = s.data() + first;
    const size_t n = s.size() - first;

    struct HtmlEsc {
        std::array<char, 8> bytes{};
        uint8_t len = 1;
    };
    static constexpr std::array<HtmlEsc, 256> kHtmlEsc = [] constexpr -> std::array<HtmlEsc, 256> {
        std::array<HtmlEsc, 256> t{};
        for (unsigned c = 0; c < 256; ++c) {
            t[c].bytes[0] = static_cast<char>(c);
            t[c].len = 1;
        }
        const auto set = [&](unsigned c, std::string_view r) -> void {
            t[c].len = static_cast<uint8_t>(r.size());
            for (size_t k = 0; k < r.size(); ++k) {
                t[c].bytes[k] = r[k];
            }
        };
        set('&', "&amp;");
        set('<', "&lt;");
        set('>', "&gt;");
        set('"', "&quot;");
        set('\'', "&#39;");
        return t;
    }();
    const auto emit_esc = [](char* dst, char ch) noexcept -> char* {
        const auto& e = kHtmlEsc[static_cast<unsigned char>(ch)];
        std::memcpy(dst, e.bytes.data(), 8);
        return dst + e.len;
    };

    const size_t base = out.size();
    const size_t max_add = (n <= 8192) ? ((n * 6) + 8) : (n + (n >> 1U) + 96);
    if (n <= 8192) {
        out.resize_and_overwrite(base + max_add, [&](char* buf, size_t /*cap*/) noexcept -> size_t {
            char* dst = buf + base;
            size_t i = 0;
#if defined(__ARM_NEON) || defined(__aarch64__)
            const uint8x16_t v_amp = vdupq_n_u8('&');
            const uint8x16_t v_lt = vdupq_n_u8('<');
            const uint8x16_t v_gt = vdupq_n_u8('>');
            const uint8x16_t v_quot = vdupq_n_u8('"');
            const uint8x16_t v_apos = vdupq_n_u8('\'');

            while (i + 16 <= n) {
                const uint8x16_t v = vld1q_u8(reinterpret_cast<const uint8_t*>(data + i));
                const uint8x16_t m0 = vorrq_u8(vceqq_u8(v, v_amp), vceqq_u8(v, v_lt));
                const uint8x16_t m1 = vorrq_u8(vceqq_u8(v, v_gt), vceqq_u8(v, v_quot));
                const uint8x16_t m = vorrq_u8(vorrq_u8(m0, m1), vceqq_u8(v, v_apos));
                const uint8x8_t narrowed = vshrn_n_u16(vreinterpretq_u16_u8(m), 4);
                uint64_t bits = vget_lane_u64(vreinterpret_u64_u8(narrowed), 0);
                if (bits == 0) {
                    vst1q_u8(reinterpret_cast<uint8_t*>(dst), v);
                    dst += 16;
                    i += 16;
                    continue;
                }
                size_t cur = 0;
                while (bits != 0) {
                    const size_t lane = static_cast<size_t>(std::countr_zero(bits)) >> 2U;
                    const size_t span = lane - cur;
                    if (span > 0) {
                        std::memcpy(dst, data + i + cur, span);
                        dst += span;
                    }
                    dst = emit_esc(dst, data[i + lane]);
                    cur = lane + 1;
                    bits &= ~(0xFULL << (lane << 2U));
                }
                if (cur < 16) {
                    const size_t tail = 16 - cur;
                    std::memcpy(dst, data + i + cur, tail);
                    dst += tail;
                }
                i += 16;
            }
#endif
            for (; i < n; ++i) {
                const char ch = data[i];
                if (ch == '&' || ch == '<' || ch == '>' || ch == '"' || ch == '\'') {
                    dst = emit_esc(dst, ch);
                } else {
                    *dst++ = ch;
                }
            }
            return static_cast<size_t>(dst - buf);
        });
        return;
    }

    // Large dirty input (>8KB): chunked to avoid 6x over-allocation.
    size_t pos = 0;
    while (pos < n) {
        const size_t chunk = std::min<size_t>(n - pos, 8192);
        append_html_escaped_simd(out, std::string_view(data + pos, chunk));
        pos += chunk;
    }
}

// Appends HTML-escaped text directly into `out`, copying clean runs in bulk.
constexpr void append_html_escaped(std::string& out, std::string_view s) {
    if !consteval {
        append_html_escaped_simd(out, s);
        return;
    }
    size_t pos = 0;
    while (pos < s.size()) {
        const size_t hit = s.find_first_of("&<>\"'", pos);
        if (hit == std::string_view::npos) {
            out.append(s.data() + pos, s.size() - pos);
            return;
        }
        if (hit > pos) {
            out.append(s.data() + pos, hit - pos);
        }
        switch (s[hit]) {
            case '&':
                out.append("&amp;", 5);
                break;
            case '<':
                out.append("&lt;", 4);
                break;
            case '>':
                out.append("&gt;", 4);
                break;
            case '"':
                out.append("&quot;", 6);
                break;
            case '\'':
                out.append("&#39;", 5);
                break;
            default:
                break;
        }
        pos = hit + 1;
    }
}

// Escapes HTML special characters to prevent XSS.
constexpr auto html_escape(std::string_view s) -> std::string {
    if consteval {
        if (s.find_first_of("&<>\"'") == std::string_view::npos) {
            return std::string(s);
        }
        std::string out;
        out.reserve(s.size() + 16);
        append_html_escaped(out, s);
        return out;
    }
    const size_t n = s.size();
    if (n == 0) {
        return {};
    }
#if defined(__ARM_NEON) || defined(__aarch64__)
    // Single-pass fused scan+copy for clean strings (avoids scanning twice before copying).
    const char* const data = s.data();
    size_t hit_pos = std::string_view::npos;
    std::string out;
    out.resize_and_overwrite(n, [&](char* buf, size_t /*cap*/) noexcept -> size_t {
        const uint8x16_t v_amp = vdupq_n_u8('&');
        const uint8x16_t v_lt = vdupq_n_u8('<');
        const uint8x16_t v_gt = vdupq_n_u8('>');
        const uint8x16_t v_quot = vdupq_n_u8('"');
        const uint8x16_t v_apos = vdupq_n_u8('\'');
        const auto match16 = [&](uint8x16_t v) noexcept -> uint8x16_t {
            const uint8x16_t m0 = vorrq_u8(vceqq_u8(v, v_amp), vceqq_u8(v, v_lt));
            const uint8x16_t m1 = vorrq_u8(vceqq_u8(v, v_gt), vceqq_u8(v, v_quot));
            return vorrq_u8(vorrq_u8(m0, m1), vceqq_u8(v, v_apos));
        };
        size_t i = 0;
        while (i + 32 <= n) {
            const uint8x16_t v0 = vld1q_u8(reinterpret_cast<const uint8_t*>(data + i));
            const uint8x16_t v1 = vld1q_u8(reinterpret_cast<const uint8_t*>(data + i + 16));
            const uint8x16_t h0 = match16(v0);
            const uint8x16_t h1 = match16(v1);
            if (vmaxvq_u8(vorrq_u8(h0, h1)) == 0) {
                vst1q_u8(reinterpret_cast<uint8_t*>(buf + i), v0);
                vst1q_u8(reinterpret_cast<uint8_t*>(buf + i + 16), v1);
                i += 32;
                continue;
            }
            if (vmaxvq_u8(h0) != 0) {
                const size_t off = detail::neon_first_nonzero(h0);
                if (off > 0) {
                    std::memcpy(buf + i, data + i, off);
                }
                hit_pos = i + off;
                return hit_pos;
            }
            vst1q_u8(reinterpret_cast<uint8_t*>(buf + i), v0);
            const size_t off = detail::neon_first_nonzero(h1);
            if (off > 0) {
                std::memcpy(buf + i + 16, data + i + 16, off);
            }
            hit_pos = i + 16 + off;
            return hit_pos;
        }
        while (i + 16 <= n) {
            const uint8x16_t v0 = vld1q_u8(reinterpret_cast<const uint8_t*>(data + i));
            const uint8x16_t h0 = match16(v0);
            if (vmaxvq_u8(h0) == 0) {
                vst1q_u8(reinterpret_cast<uint8_t*>(buf + i), v0);
                i += 16;
                continue;
            }
            const size_t off = detail::neon_first_nonzero(h0);
            if (off > 0) {
                std::memcpy(buf + i, data + i, off);
            }
            hit_pos = i + off;
            return hit_pos;
        }
        for (; i < n; ++i) {
            const char c = data[i];
            if (c == '&' || c == '<' || c == '>' || c == '"' || c == '\'') {
                hit_pos = i;
                return hit_pos;
            }
            buf[i] = c;
        }
        return n;
    });
    if (hit_pos == std::string_view::npos) {
        return out;
    }
    append_html_escaped_simd(out, s.substr(hit_pos));
    return out;
#else
    const size_t first = detail::find_first_html_special_simd(s, 0);
    if (first == std::string_view::npos) {
        return std::string(s);
    }
    std::string out;
    out.reserve(n + (n >> 3U) + 16);
    if (first > 0) {
        out.append(s.data(), first);
    }
    append_html_escaped_simd(out, s.substr(first));
    return out;
#endif
}

// Returns the URL view unchanged if it uses a safe scheme, otherwise returns "#".
// Blocks javascript:, data:, vbscript:, and other executable schemes (zero heap allocation).
inline auto safe_url_view(std::string_view url) noexcept -> std::string_view {
    const auto start = url.find_first_not_of(" \t\r\n");
    if (start == std::string_view::npos) {
        return "";
    }
    const auto trimmed = url.substr(start);

    if (trimmed.empty() || trimmed.starts_with('/') || trimmed.starts_with('#') || trimmed.starts_with('?') ||
        trimmed.starts_with("//")) {
        return url;
    }

    const auto sep = trimmed.find_first_of(":/?#");
    if (sep == std::string_view::npos || trimmed[sep] != ':') {
        return url; // Relative path like "users/1", "wiki/Help:Contents", or "page?next=https://..."
    }
    const auto colon = sep;

    // Check scheme
    static constexpr std::array<std::string_view, 4> safe_schemes = {"http", "https", "mailto", "tel"};
    const auto scheme = trimmed.substr(0, colon);
    auto scheme_matches = [](std::string_view s, std::string_view p) noexcept -> bool {
        if (s.size() != p.size()) {
            return false;
        }
        for (size_t i = 0; i < s.size(); ++i) {
            const auto a = static_cast<unsigned char>(s[i]);
            const auto lower = (a >= 'A' && a <= 'Z') ? static_cast<unsigned char>(a | 0x20U) : a;
            if (lower != static_cast<unsigned char>(p[i])) {
                return false;
            }
        }
        return true;
    };

    if (std::ranges::any_of(safe_schemes, [&](std::string_view p) -> bool { return scheme_matches(scheme, p); })) {
        return url;
    }

    return "#";
}

// Returns the URL unchanged if it uses a safe scheme, otherwise returns "#".
inline auto safe_url(std::string_view url) -> std::string {
    return std::string(safe_url_view(url));
}

inline auto url_decode(std::string_view str) -> std::string {
    const char* const data = str.data();
    const size_t n = str.size();
    if (n == 0) {
        return {};
    }
    std::string res;
    res.resize_and_overwrite(n, [&](char* buf, size_t /*cap*/) noexcept -> size_t {
        char* out = buf;
        size_t i = 0;

#if defined(__ARM_NEON) || defined(__aarch64__)
        if (n >= 16) {
            const uint8x16_t v_pct = vdupq_n_u8('%');
            const uint8x16_t v_plus = vdupq_n_u8('+');
            while (i + 16 <= n) {
                const uint8x16_t v = vld1q_u8(reinterpret_cast<const uint8_t*>(data + i));
                const uint8x16_t m = vorrq_u8(vceqq_u8(v, v_pct), vceqq_u8(v, v_plus));
                const uint8x8_t narrowed = vshrn_n_u16(vreinterpretq_u16_u8(m), 4);
                uint64_t bits = vget_lane_u64(vreinterpret_u64_u8(narrowed), 0);
                if (bits == 0) {
                    vst1q_u8(reinterpret_cast<uint8_t*>(out), v);
                    out += 16;
                    i += 16;
                    continue;
                }
                size_t cur = 0;
                while (bits != 0) {
                    const size_t lane = static_cast<size_t>(std::countr_zero(bits)) >> 2U;
                    if (lane < cur) {
                        bits &= ~(0xFULL << (lane << 2U));
                        continue;
                    }
                    if (const size_t span = lane - cur; span > 0) {
                        std::memcpy(out, data + i + cur, span);
                        out += span;
                    }
                    if (data[i + lane] == '+') {
                        *out++ = ' ';
                        cur = lane + 1;
                    } else if (i + lane + 2 < n) {
                        const int hi = detail::kHexVal[static_cast<unsigned char>(data[i + lane + 1])];
                        const int lo = detail::kHexVal[static_cast<unsigned char>(data[i + lane + 2])];
                        if ((hi | lo) >= 0) {
                            *out++ = static_cast<char>((hi << 4) | lo);
                            cur = lane + 3;
                        } else {
                            *out++ = '%';
                            cur = lane + 1;
                        }
                    } else {
                        *out++ = '%';
                        cur = lane + 1;
                    }
                    bits &= ~(0xFULL << (lane << 2U));
                }
                if (cur <= 16) {
                    if (const size_t tail = 16 - cur; tail > 0) {
                        std::memcpy(out, data + i + cur, tail);
                        out += tail;
                    }
                    i += 16;
                } else {
                    i += cur;
                }
            }
        }
#endif

        while (i < n) {
            const char c = data[i];
            if (c == '+') {
                *out++ = ' ';
                ++i;
            } else if (c == '%' && i + 2 < n) {
                const int hi = detail::kHexVal[static_cast<unsigned char>(data[i + 1])];
                const int lo = detail::kHexVal[static_cast<unsigned char>(data[i + 2])];
                if ((hi | lo) >= 0) {
                    *out++ = static_cast<char>((hi << 4) | lo);
                    i += 3;
                } else {
                    *out++ = '%';
                    ++i;
                }
            } else {
                *out++ = c;
                ++i;
            }
        }
        return static_cast<size_t>(out - buf);
    });
    return res;
}

// Percent-decodes a path segment. Unlike url_decode, '+' stays '+' (it only means space in a query string).
inline auto url_decode_path(std::string_view str) -> std::string {
    const char* const data = str.data();
    const size_t n = str.size();
    std::string res;
    res.resize(n);
    char* out = res.data();
    size_t i = 0;

    while (i < n) {
        const char c = data[i];
        if (c == '%' && i + 2 < n) {
            const int hi = detail::kHexVal[static_cast<unsigned char>(data[i + 1])];
            const int lo = detail::kHexVal[static_cast<unsigned char>(data[i + 2])];
            if ((hi | lo) >= 0) {
                *out++ = static_cast<char>((hi << 4) | lo);
                i += 3;
                continue;
            }
        }
        *out++ = c;
        ++i;
    }
    res.resize(static_cast<size_t>(out - res.data()));
    return res;
}

// Percent-encodes everything but RFC 3986 unreserved characters (A-Z a-z 0-9 - . _ ~),
// so the result is safe as a path segment or a query value.
inline auto url_encode(std::string_view str) -> std::string {
    static constexpr std::array<char, 16> hex = {'0', '1', '2', '3', '4', '5', '6', '7',
                                                 '8', '9', 'A', 'B', 'C', 'D', 'E', 'F'};
    const char* const data = str.data();
    const size_t n = str.size();
    if (n == 0) {
        return {};
    }
    std::string res;
    res.resize_and_overwrite(n * 3, [&](char* buf, size_t /*cap*/) noexcept -> size_t {
        char* dst = buf;
        size_t i = 0;

#if defined(__ARM_NEON) || defined(__aarch64__)
        if (n >= 16) {
            const uint8x16_t v_a_lo = vdupq_n_u8('a');
            const uint8x16_t v_A_lo = vdupq_n_u8('A');
            const uint8x16_t v_0_lo = vdupq_n_u8('0');
            const uint8x16_t v_26 = vdupq_n_u8(26);
            const uint8x16_t v_10 = vdupq_n_u8(10);
            const uint8x16_t v_dash = vdupq_n_u8('-');
            const uint8x16_t v_dot = vdupq_n_u8('.');
            const uint8x16_t v_under = vdupq_n_u8('_');
            const uint8x16_t v_tilde = vdupq_n_u8('~');

            while (i + 16 <= n) {
                const uint8x16_t v = vld1q_u8(reinterpret_cast<const uint8_t*>(data + i));
                const uint8x16_t is_lo = vcltq_u8(vsubq_u8(v, v_a_lo), v_26);
                const uint8x16_t is_up = vcltq_u8(vsubq_u8(v, v_A_lo), v_26);
                const uint8x16_t is_dg = vcltq_u8(vsubq_u8(v, v_0_lo), v_10);
                const uint8x16_t is_sym = vorrq_u8(vorrq_u8(vceqq_u8(v, v_dash), vceqq_u8(v, v_dot)),
                                                   vorrq_u8(vceqq_u8(v, v_under), vceqq_u8(v, v_tilde)));
                const uint8x16_t bad = vmvnq_u8(vorrq_u8(vorrq_u8(is_lo, is_up), vorrq_u8(is_dg, is_sym)));
                const uint8x8_t narrowed = vshrn_n_u16(vreinterpretq_u16_u8(bad), 4);
                uint64_t bits = vget_lane_u64(vreinterpret_u64_u8(narrowed), 0);
                if (bits == 0) {
                    vst1q_u8(reinterpret_cast<uint8_t*>(dst), v);
                    dst += 16;
                    i += 16;
                    continue;
                }
                size_t cur = 0;
                while (bits != 0) {
                    const size_t lane = static_cast<size_t>(std::countr_zero(bits)) >> 2U;
                    if (const size_t span = lane - cur; span > 0) {
                        std::memcpy(dst, data + i + cur, span);
                        dst += span;
                    }
                    const auto c = static_cast<unsigned char>(data[i + lane]);
                    dst[0] = '%';
                    dst[1] = hex[c >> 4U];
                    dst[2] = hex[c & 0x0FU];
                    dst += 3;
                    cur = lane + 1;
                    bits &= ~(0xFULL << (lane << 2U));
                }
                if (const size_t tail = 16 - cur; tail > 0) {
                    std::memcpy(dst, data + i + cur, tail);
                    dst += tail;
                }
                i += 16;
            }
        }
#endif

        for (; i < n; ++i) {
            const auto c = static_cast<unsigned char>(data[i]);
            if (detail::kUnreserved[c] != 0) {
                *dst++ = static_cast<char>(c);
            } else {
                dst[0] = '%';
                dst[1] = hex[c >> 4U];
                dst[2] = hex[c & 0x0FU];
                dst += 3;
            }
        }
        return static_cast<size_t>(dst - buf);
    });
    return res;
}

inline auto base64_encode(std::string_view in) -> std::string {
    static constexpr std::array<char, 64> lookup = {
        'A', 'B', 'C', 'D', 'E', 'F', 'G', 'H', 'I', 'J', 'K', 'L', 'M', 'N', 'O', 'P', 'Q', 'R', 'S', 'T', 'U', 'V',
        'W', 'X', 'Y', 'Z', 'a', 'b', 'c', 'd', 'e', 'f', 'g', 'h', 'i', 'j', 'k', 'l', 'm', 'n', 'o', 'p', 'q', 'r',
        's', 't', 'u', 'v', 'w', 'x', 'y', 'z', '0', '1', '2', '3', '4', '5', '6', '7', '8', '9', '+', '/'};
    const size_t n = in.size();
    const size_t out_len = ((n + 2) / 3) * 4;
    std::string out;
    out.resize_and_overwrite(out_len, [&](char* buf, size_t /*cap*/) noexcept -> size_t {
        const auto* src = reinterpret_cast<const uint8_t*>(in.data());
        auto* dst = reinterpret_cast<uint8_t*>(buf);
        size_t i = 0;

#if defined(__ARM_NEON) || defined(__aarch64__)
        const uint8x16x4_t tbl = vld1q_u8_x4(reinterpret_cast<const uint8_t*>(lookup.data()));
        const uint8x16_t mask_3f = vdupq_n_u8(0x3F);
        const auto enc48 = [&](const uint8_t* p, uint8_t* q) noexcept -> void {
            const uint8x16x3_t in3 = vld3q_u8(p);
            uint8x16x4_t enc;
            enc.val[0] = vqtbl4q_u8(tbl, vshrq_n_u8(in3.val[0], 2));
            enc.val[1] = vqtbl4q_u8(tbl, vandq_u8(vsliq_n_u8(vshrq_n_u8(in3.val[1], 4), in3.val[0], 4), mask_3f));
            enc.val[2] = vqtbl4q_u8(tbl, vandq_u8(vsliq_n_u8(vshrq_n_u8(in3.val[2], 6), in3.val[1], 2), mask_3f));
            enc.val[3] = vqtbl4q_u8(tbl, vandq_u8(in3.val[2], mask_3f));
            vst4q_u8(q, enc);
        };
        while (i + 96 <= n) {
            enc48(src + i, dst);
            enc48(src + i + 48, dst + 64);
            i += 96;
            dst += 128;
        }
        if (i + 48 <= n) {
            enc48(src + i, dst);
            i += 48;
            dst += 64;
        }
#endif

        while (i + 3 <= n) {
            const uint32_t v = (static_cast<uint32_t>(src[i]) << 16U) | (static_cast<uint32_t>(src[i + 1]) << 8U) |
                               static_cast<uint32_t>(src[i + 2]);
            dst[0] = static_cast<uint8_t>(lookup[(v >> 18U) & 0x3FU]);
            dst[1] = static_cast<uint8_t>(lookup[(v >> 12U) & 0x3FU]);
            dst[2] = static_cast<uint8_t>(lookup[(v >> 6U) & 0x3FU]);
            dst[3] = static_cast<uint8_t>(lookup[v & 0x3FU]);
            i += 3;
            dst += 4;
        }
        const size_t rem = n - i;
        if (rem == 1) {
            const uint32_t v = static_cast<uint32_t>(src[i]) << 16U;
            dst[0] = static_cast<uint8_t>(lookup[(v >> 18U) & 0x3FU]);
            dst[1] = static_cast<uint8_t>(lookup[(v >> 12U) & 0x3FU]);
            dst[2] = '=';
            dst[3] = '=';
        } else if (rem == 2) {
            const uint32_t v = (static_cast<uint32_t>(src[i]) << 16U) | (static_cast<uint32_t>(src[i + 1]) << 8U);
            dst[0] = static_cast<uint8_t>(lookup[(v >> 18U) & 0x3FU]);
            dst[1] = static_cast<uint8_t>(lookup[(v >> 12U) & 0x3FU]);
            dst[2] = static_cast<uint8_t>(lookup[(v >> 6U) & 0x3FU]);
            dst[3] = '=';
        }
        return out_len;
    });
    return out;
}

inline auto base64_decode_into(std::string_view in, uint8_t* dst_start) noexcept -> size_t {
    const size_t n = in.size();
    const auto* src = reinterpret_cast<const uint8_t*>(in.data());
    uint8_t* dst = dst_start;
    size_t i = 0;

#if defined(__ARM_NEON) || defined(__aarch64__)
    // Muła-Lemire 3-table NEON Base64 decoder (zero register spills, exact validation over all 256 byte values).
    static constexpr std::array<uint8_t, 16> kHiLut = {0x10, 0x10, 0x01, 0x02, 0x04, 0x08, 0x04, 0x08,
                                                       0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x10};
    static constexpr std::array<uint8_t, 16> kLoLut = {0x15, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11,
                                                       0x11, 0x11, 0x13, 0x1A, 0x1B, 0x1B, 0x1B, 0x1A};
    static constexpr std::array<uint8_t, 16> kShiftLut = {0,
                                                          0,
                                                          19,
                                                          4,
                                                          static_cast<uint8_t>(-65),
                                                          static_cast<uint8_t>(-65),
                                                          static_cast<uint8_t>(-71),
                                                          static_cast<uint8_t>(-71),
                                                          0,
                                                          0,
                                                          0,
                                                          0,
                                                          0,
                                                          0,
                                                          0,
                                                          0};

    const uint8x16_t hi_lut = vld1q_u8(kHiLut.data());
    const uint8x16_t lo_lut = vld1q_u8(kLoLut.data());
    const uint8x16_t sh_lut = vld1q_u8(kShiftLut.data());
    const uint8x16_t v_0f = vdupq_n_u8(0x0F);
    const uint8x16_t v_slash = vdupq_n_u8('/');
    const uint8x16_t v_m3 = vdupq_n_u8(static_cast<uint8_t>(-3));

    const auto decode16 = [&](uint8x16_t c, uint8x16_t& err_acc) noexcept -> uint8x16_t {
        const uint8x16_t hi = vshrq_n_u8(c, 4);
        const uint8x16_t lo = vandq_u8(c, v_0f);
        const uint8x16_t bad = vandq_u8(vqtbl1q_u8(lo_lut, lo), vqtbl1q_u8(hi_lut, hi));
        err_acc = vorrq_u8(err_acc, bad);
        const uint8x16_t off = vaddq_u8(vqtbl1q_u8(sh_lut, hi), vandq_u8(vceqq_u8(c, v_slash), v_m3));
        return vaddq_u8(c, off);
    };

    while (i + 64 <= n) {
        const uint8x16x4_t in4 = vld4q_u8(src + i);
        uint8x16_t err = vdupq_n_u8(0);
        const uint8x16_t d0 = decode16(in4.val[0], err);
        const uint8x16_t d1 = decode16(in4.val[1], err);
        const uint8x16_t d2 = decode16(in4.val[2], err);
        const uint8x16_t d3 = decode16(in4.val[3], err);
        if (vmaxvq_u8(err) != 0) {
            break;
        }
        uint8x16x3_t dec;
        dec.val[0] = vorrq_u8(vshlq_n_u8(d0, 2), vshrq_n_u8(d1, 4));
        dec.val[1] = vorrq_u8(vshlq_n_u8(d1, 4), vshrq_n_u8(d2, 2));
        dec.val[2] = vorrq_u8(vshlq_n_u8(d2, 6), d3);
        vst3q_u8(dst, dec);
        i += 64;
        dst += 48;
    }
#endif

    uint32_t val = 0;
    int valb = -8;
    for (; i < n; ++i) {
        const int d = detail::kB64Decode[src[i]];
        if (d < 0) {
            break;
        }
        val = (val << 6U) + static_cast<uint32_t>(d);
        valb += 6;
        if (valb >= 0) {
            *dst++ = static_cast<uint8_t>((val >> static_cast<uint32_t>(valb)) & 0xFFU);
            valb -= 8;
        }
    }
    if (i < n) {
        if (src[i] != '=') {
            return 0;
        }
        const size_t pad = n - i;
        for (size_t j = i; j < n; ++j) {
            if (src[j] != '=') {
                return 0;
            }
        }
        if ((valb == -4 && pad != 2) || (valb == -6 && pad != 1) || (valb != -4 && valb != -6)) {
            return 0;
        }
    } else if (valb == -2) {
        return 0;
    }
    if ((valb == -4 && (val & 0x0FU) != 0) || (valb == -6 && (val & 0x03U) != 0)) {
        return 0;
    }
    return static_cast<size_t>(dst - dst_start);
}

inline auto base64_decode(std::string_view in) -> std::string {
    std::string out;
    out.resize_and_overwrite(((in.size() * 3) / 4) + 4, [&](char* buf, size_t /*cap*/) noexcept -> size_t {
        return base64_decode_into(in, reinterpret_cast<uint8_t*>(buf));
    });
    return out;
}

} // namespace sanitize
// NOLINTEND(cppcoreguidelines-pro-bounds-pointer-arithmetic,cppcoreguidelines-pro-type-reinterpret-cast,cppcoreguidelines-pro-bounds-avoid-unchecked-container-access,cppcoreguidelines-pro-bounds-constant-array-index,bugprone-signed-bitwise,bugprone-signed-char-misuse,cert-str34-c)
