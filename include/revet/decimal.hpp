#pragma once

#include <algorithm>
#include <array>
#include <compare>
#include <cstdint>
#include <ranges>
#include <stdexcept>
#include <string>
#include <string_view>

// Exact decimal arithmetic for money, matching Postgres numeric: a 128-bit integer
// and a scale, so 12.3400 is 123400 at scale 4. Holds up to 38 significant digits.
// Any result that does not fit throws DecimalError instead of losing precision.
//
// Scale follows Postgres: + and - use the larger scale, * adds the scales.
// to_string() keeps trailing zeros, so a value reads back as Postgres printed it.
namespace revet {

class DecimalError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

enum class Rounding : std::uint8_t {
    HalfUp,  // ties away from zero: Postgres round(), Ruby BigDecimal's default
    HalfEven // ties to the even neighbor
};

class Decimal {
public:
    Decimal() = default;

    // Accepts [+-]digits[.digits], the form Postgres prints. NaN, Infinity and
    // exponents are rejected.
    static auto parse(std::string_view text) -> Decimal {
        std::string_view s = text;
        bool negative = false;
        if (!s.empty() && (s.front() == '-' || s.front() == '+')) {
            negative = s.front() == '-';
            s.remove_prefix(1);
        }
        const auto dot = s.find('.');
        const auto whole = s.substr(0, dot);
        const auto frac = dot == std::string_view::npos ? std::string_view{} : s.substr(dot + 1);
        if (whole.empty() && frac.empty()) {
            throw DecimalError("decimal: invalid number");
        }
        if (dot != std::string_view::npos && frac.empty()) {
            throw DecimalError("decimal: invalid number");
        }
        if (frac.size() > kMaxScale) {
            throw DecimalError("decimal: scale too large");
        }
        // Single-pass 64-bit fast path for <= 18 total digits (fits in uint64_t without overflow).
        if (whole.size() + frac.size() <= 18) {
            std::uint64_t acc = 0;
            for (const char c : whole) {
                const auto d = static_cast<unsigned>(static_cast<unsigned char>(c - '0'));
                if (d > 9U) {
                    throw DecimalError("decimal: invalid number");
                }
                acc = (acc * 10U) + d;
            }
            for (const char c : frac) {
                const auto d = static_cast<unsigned>(static_cast<unsigned char>(c - '0'));
                if (d > 9U) {
                    throw DecimalError("decimal: invalid number");
                }
                acc = (acc * 10U) + d;
            }
            const auto value = static_cast<wide>(acc);
            return {negative ? -value : value, static_cast<int>(frac.size())};
        }
        const auto is_digit = [](char c) -> bool { return c >= '0' && c <= '9'; };
        if (!std::ranges::all_of(whole, is_digit) || !std::ranges::all_of(frac, is_digit)) {
            throw DecimalError("decimal: invalid number");
        }
        const auto shift_in = [](wide acc, char c) -> wide { return add_checked(mul_checked(acc, 10), c - '0'); };
        const wide value = std::ranges::fold_left(frac, std::ranges::fold_left(whole, wide{0}, shift_in), shift_in);
        return {negative ? -value : value, static_cast<int>(frac.size())};
    }

    static auto from_int(std::int64_t value) -> Decimal {
        return {value, 0};
    }

    [[nodiscard]] auto scale() const -> int {
        return scale_;
    }
    [[nodiscard]] auto is_zero() const -> bool {
        return value_ == 0;
    }
    [[nodiscard]] auto is_negative() const -> bool {
        return value_ < 0;
    }

    [[nodiscard]] auto to_string() const -> std::string {
        std::array<char, 64> rev{};
        std::size_t n = 0;
        const uwide mag = value_ < 0 ? static_cast<uwide>(-value_) : static_cast<uwide>(value_);
        // NOLINTBEGIN(cppcoreguidelines-pro-bounds-constant-array-index,cppcoreguidelines-pro-bounds-pointer-arithmetic,cppcoreguidelines-pro-bounds-avoid-unchecked-container-access)
        if (mag <= static_cast<uwide>(UINT64_MAX)) {
            auto v = static_cast<std::uint64_t>(mag);
            while (v != 0 || n == 0) {
                rev[n++] = static_cast<char>('0' + (v % 10U));
                v /= 10U;
            }
        } else {
            uwide v = mag;
            while (v > static_cast<uwide>(UINT64_MAX)) {
                constexpr std::uint64_t kChunk = 1'000'000'000ULL;
                auto rem = static_cast<std::uint64_t>(v % kChunk);
                v /= kChunk;
                for (int k = 0; k < 9; ++k) {
                    rev[n++] = static_cast<char>('0' + (rem % 10U));
                    rem /= 10U;
                }
            }
            auto lo = static_cast<std::uint64_t>(v);
            while (lo != 0 || n == 0) {
                rev[n++] = static_cast<char>('0' + (lo % 10U));
                lo /= 10U;
            }
        }
        const auto s = static_cast<std::size_t>(scale_);
        while (n <= s) {
            rev[n++] = '0';
        }
        const std::size_t total = n + (value_ < 0 ? 1U : 0U) + (scale_ > 0 ? 1U : 0U);
        std::string out;
        out.resize_and_overwrite(total, [&](char* buf, std::size_t /*cap*/) noexcept -> std::size_t {
            char* p = buf;
            if (value_ < 0) {
                *p++ = '-';
            }
            for (std::size_t i = n; i > 0; --i) {
                if (scale_ > 0 && i == s) {
                    *p++ = '.';
                }
                *p++ = rev[i - 1];
            }
            return total;
        });
        // NOLINTEND(cppcoreguidelines-pro-bounds-constant-array-index,cppcoreguidelines-pro-bounds-pointer-arithmetic,cppcoreguidelines-pro-bounds-avoid-unchecked-container-access)
        return out;
    }

    friend auto operator+(const Decimal& a, const Decimal& b) -> Decimal {
        const auto [x, y, scale] = aligned(a, b);
        return {add_checked(x, y), scale};
    }
    friend auto operator-(const Decimal& a, const Decimal& b) -> Decimal {
        const auto [x, y, scale] = aligned(a, b);
        return {add_checked(x, -y), scale};
    }
    friend auto operator*(const Decimal& a, const Decimal& b) -> Decimal {
        const int scale = a.scale_ + b.scale_;
        if (scale > kMaxScale) {
            throw DecimalError("decimal: scale too large");
        }
        return {mul_checked(a.value_, b.value_), scale};
    }
    auto operator-() const -> Decimal {
        return {-value_, scale_};
    }
    auto operator+=(const Decimal& o) -> Decimal& {
        return *this = *this + o;
    }
    auto operator-=(const Decimal& o) -> Decimal& {
        return *this = *this - o;
    }

    // Value comparison: 1.50 equals 1.5. Never overflows or throws for valid Decimals.
    friend auto operator==(const Decimal& a, const Decimal& b) -> bool {
        return (a <=> b) == std::strong_ordering::equal;
    }
    friend auto operator<=>(const Decimal& a, const Decimal& b) -> std::strong_ordering {
        if (a.value_ == 0 && b.value_ == 0) {
            return std::strong_ordering::equal;
        }
        if (a.value_ <= 0 && b.value_ > 0) {
            return std::strong_ordering::less;
        }
        if (a.value_ >= 0 && b.value_ < 0) {
            return std::strong_ordering::greater;
        }
        if (a.scale_ == b.scale_) {
            return a.value_ <=> b.value_;
        }
        if (a.scale_ > b.scale_) {
            const wide p = pow10(a.scale_ - b.scale_);
            const wide q = a.value_ / p;
            const wide r = a.value_ % p;
            if (q != b.value_) {
                return q <=> b.value_;
            }
            return r <=> wide{0};
        }
        return 0 <=> (b <=> a);
    }

    // Changes scale, rounding if digits are dropped.
    [[nodiscard]] auto rescale(int new_scale, Rounding mode = Rounding::HalfUp) const -> Decimal {
        check_scale(new_scale);
        if (new_scale >= scale_) {
            return {mul_checked(value_, pow10(new_scale - scale_)), new_scale};
        }
        return {divide_rounded(value_, pow10(scale_ - new_scale), mode), new_scale};
    }

    // a / b at the requested scale. Throws on division by zero.
    [[nodiscard]] auto divide(const Decimal& divisor, int result_scale,
                              Rounding mode = Rounding::HalfUp) const -> Decimal {
        check_scale(result_scale);
        if (divisor.value_ == 0) {
            throw DecimalError("decimal: division by zero");
        }
        if (value_ == 0) {
            return {0, result_scale};
        }
        // value / 10^s ÷ d / 10^t = (value * 10^(r + t - s)) / d, at scale r.
        const int shift = result_scale + divisor.scale_ - scale_;
        if (shift >= 0) {
            return {divide_rounded(mul_checked(value_, pow10(shift)), divisor.value_, mode), result_scale};
        }
        return {divide_rounded(value_, mul_checked(divisor.value_, pow10(-shift)), mode), result_scale};
    }

private:
    __extension__ using wide = __int128;
    __extension__ using uwide = unsigned __int128;

    static constexpr int kMaxScale = 38;
    static constexpr wide kMax = static_cast<wide>((static_cast<uwide>(1) << 127) - 1);

    Decimal(wide value, int scale) : value_(value), scale_(scale) {}

    static void check_scale(int scale) {
        if (scale < 0 || scale > kMaxScale) {
            throw DecimalError("decimal: scale out of range");
        }
    }

    static constexpr auto pow10_table() -> std::array<wide, kMaxScale + 1> {
        std::array<wide, kMaxScale + 1> t{};
        t[0] = 1;
        for (int i = 1; i <= kMaxScale; ++i) {
            t[static_cast<std::size_t>(i)] = t[static_cast<std::size_t>(i - 1)] * 10;
        }
        return t;
    }

    static auto pow10(int n) -> wide {
        static constexpr auto kTable = pow10_table();
        check_scale(n);
        return kTable.at(static_cast<std::size_t>(n));
    }

    static auto add_checked(wide a, wide b) -> wide {
        if ((b > 0 && a > kMax - b) || (b < 0 && a < -kMax - b)) {
            throw DecimalError("decimal: overflow");
        }
        return a + b;
    }

    static auto mul_checked(wide a, wide b) -> wide {
        if (a == 0 || b == 0) {
            return 0;
        }
        const wide abs_a = a < 0 ? -a : a;
        const wide abs_b = b < 0 ? -b : b;
        if (abs_a > kMax / abs_b) {
            throw DecimalError("decimal: overflow");
        }
        return a * b;
    }

    static auto divide_rounded(wide n, wide d, Rounding mode) -> wide {
        wide q = n / d;
        const wide r = n % d;
        if (r == 0) {
            return q;
        }
        const wide abs_r = r < 0 ? -r : r;
        const wide abs_d = d < 0 ? -d : d;
        // Compare remainder to half the divisor without overflowing r * 2.
        const wide other = abs_d - abs_r;
        const bool above_half = abs_r > other;
        const bool tie = abs_r == other;
        if (above_half || (tie && (mode == Rounding::HalfUp || q % 2 != 0))) {
            q += ((n < 0) != (d < 0)) ? -1 : 1;
        }
        return q;
    }

    struct Aligned {
        wide x;
        wide y;
        int scale;
    };
    static auto aligned(const Decimal& a, const Decimal& b) -> Aligned {
        if (a.scale_ == b.scale_) {
            return {.x = a.value_, .y = b.value_, .scale = a.scale_};
        }
        if (a.scale_ > b.scale_) {
            return {.x = a.value_, .y = mul_checked(b.value_, pow10(a.scale_ - b.scale_)), .scale = a.scale_};
        }
        return {.x = mul_checked(a.value_, pow10(b.scale_ - a.scale_)), .y = b.value_, .scale = b.scale_};
    }

    wide value_ = 0;
    int scale_ = 0;
};

} // namespace revet
