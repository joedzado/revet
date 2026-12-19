#pragma once
#include <array>
#include <bit>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <format>
#include <limits>
#include <optional>
#include <ranges>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

namespace db {
struct Read {};  // read-only handle — no write lock acquired
struct Write {}; // write handle — acquires pool write lock on construction

using Row = std::vector<std::string>;
using Result = std::vector<Row>;

namespace detail {
template<typename T>
struct is_optional : std::false_type {};
template<typename T>
struct is_optional<std::optional<T>> : std::true_type {};

// Whether v is the double nearest some decimal of at most 15 significant digits. An engine
// renders a float column as text with 15 digits or more, so for such a value that text parses
// back to v itself, and a reader that would have parsed the text may take the stored double
// instead. Any other value (one carrying rounding noise in its last digits, say) parses to a
// different double under an engine that prints 15, and goes through the text so a typed read
// and a text read of one column always agree. False is always a safe answer.
[[nodiscard]] inline auto reads_back_from_15_digits(double v) -> bool {
    static constexpr std::array<double, 23> k_pow10 = {1e0,  1e1,  1e2,  1e3,  1e4,  1e5,  1e6,  1e7,
                                                       1e8,  1e9,  1e10, 1e11, 1e12, 1e13, 1e14, 1e15,
                                                       1e16, 1e17, 1e18, 1e19, 1e20, 1e21, 1e22};
    if (v == 0.0) {
        return !std::signbit(v);
    }
    const auto bits = std::bit_cast<std::uint64_t>(v);
    const auto biased = static_cast<int>((bits >> 52U) & 0x7FFU);
    if (biased == 0 || biased == 0x7FF) {
        return false; // subnormal, infinite or not a number
    }
    const double mag = std::fabs(v);
    // mag is in [2^e2, 2^(e2+1)), so its decimal exponent is this estimate or one more
    // (1233/4096 is log10 of 2, rounded down). The scale that makes mag a 15-digit integer
    // follows; every power of ten up to 22 is exact in a double.
    const int e2 = biased - 1023;
    const int product = e2 * 1233;
    int shift = 14 - ((product >= 0 ? product : product - 4095) / 4096); // the division floors
    const auto scaled = [mag](int by) -> double {
        const double scale = k_pow10.at(static_cast<size_t>(by < 0 ? -by : by));
        return std::nearbyint(by >= 0 ? mag * scale : mag / scale);
    };
    if (shift < -21 || shift > 22) {
        return false;
    }
    double digits = scaled(shift);
    if (digits >= 1e15) {
        --shift;
        digits = scaled(shift);
    }
    if (!(digits < 1e15)) {
        return false;
    }
    // digits and the scale are exact, so this one operation rounds once: it is the double nearest
    // the decimal, which is what parsing that decimal gives.
    const double scale = k_pow10.at(static_cast<size_t>(shift < 0 ? -shift : shift));
    return (shift >= 0 ? digits / scale : digits * scale) == mag;
}

template<typename T>
auto convert_sv(std::string_view s, size_t col) -> T {
    if constexpr (std::is_same_v<T, std::string>) {
        return std::string(s);
    } else if constexpr (std::is_same_v<T, bool>) {
        // SQLite stores 0/1, Postgres prints t/f.
        auto ieq = [](std::string_view a, std::string_view b) noexcept -> bool {
            if (a.size() != b.size()) {
                return false;
            }
            for (size_t i = 0; i < a.size(); ++i) {
                const auto ca = static_cast<unsigned char>(a[i]);
                const auto cb = static_cast<unsigned char>(b[i]);
                if (((ca >= 'A' && ca <= 'Z') ? (ca | 0x20U) : ca) != cb) {
                    return false;
                }
            }
            return true;
        };
        if (s.empty() || s == "0" || ieq(s, "f") || ieq(s, "false") || ieq(s, "no") || ieq(s, "off")) {
            return false;
        }
        return true;
    } else if constexpr (std::is_arithmetic_v<T>) {
        T out{};
        const char* const begin = s.data();
        const char* const end = begin + s.size();
        const auto [ptr, ec] = std::from_chars(begin, end, out);
        if (ec != std::errc{} || ptr != end) {
            // SQLite may print an integer-valued REAL as "3.0".
            if constexpr (std::is_integral_v<T>) {
                double d = 0;
                const auto [p2, e2] = std::from_chars(begin, end, d);
                const auto in_range = [](double v) -> bool {
                    if (!std::isfinite(v) || std::trunc(v) != v) {
                        return false;
                    }
                    if (v < static_cast<double>(std::numeric_limits<T>::lowest())) {
                        return false;
                    }
                    // For 64-bit integers, static_cast<double>(max()) rounds up to 2^63 or 2^64,
                    // which is strictly greater than max(), so require strict <.
                    if constexpr (sizeof(T) >= 8) {
                        return v < static_cast<double>(std::numeric_limits<T>::max());
                    } else {
                        return v <= static_cast<double>(std::numeric_limits<T>::max());
                    }
                };
                if (e2 == std::errc{} && p2 == end && in_range(d) && d == static_cast<double>(static_cast<T>(d))) {
                    return static_cast<T>(d);
                }
            }
            throw std::runtime_error(std::format("db: column {} holds \"{}\", not a number", col, s));
        }
        return out;
    } else {
        // Any type constructible from text, such as revet::Decimal via its parse().
        if constexpr (requires { T::parse(s); }) {
            return T::parse(s);
        } else if constexpr (requires { T::parse(std::string(s)); }) {
            return T::parse(std::string(s));
        } else if constexpr (std::is_constructible_v<T, std::string_view>) {
            return T(s);
        } else {
            return T(std::string(s));
        }
    }
}

// Column text -> T. std::optional<T> takes NULL; any other T throws on NULL or bad text.
template<typename T>
auto convert(const std::optional<std::string>& cell, size_t col) -> T {
    if constexpr (is_optional<T>::value) {
        if (!cell) {
            return std::nullopt;
        }
        return convert<typename T::value_type>(cell, col);
    } else {
        if (!cell) {
            throw std::runtime_error(std::format("db: column {} is NULL; read it as std::optional", col));
        }
        return convert_sv<T>(*cell, col);
    }
}

template<typename T>
auto convert(std::optional<std::string>&& cell, size_t col) -> T {
    if constexpr (is_optional<T>::value) {
        if (!cell) {
            return std::nullopt;
        }
        return convert<typename T::value_type>(std::move(cell), col);
    } else {
        if (!cell) {
            throw std::runtime_error(std::format("db: column {} is NULL; read it as std::optional", col));
        }
        if constexpr (std::is_same_v<T, std::string>) {
            return std::move(*cell);
        } else {
            return convert_sv<T>(*cell, col);
        }
    }
}

template<typename... Cols, typename RowT, size_t... I>
auto typed_row(const RowT& row, std::index_sequence<I...> /*unused*/) -> std::tuple<Cols...> {
    if (row.size() < sizeof...(Cols)) {
        throw std::runtime_error(
            std::format("db: query returned {} columns, expected {}", row.size(), sizeof...(Cols)));
    }
    return std::tuple<Cols...>{convert<Cols>(row.at(I), I)...};
}

template<typename... Cols, typename RowT, size_t... I>
auto typed_row_move(RowT& row, std::index_sequence<I...> /*unused*/) -> std::tuple<Cols...> {
    if (row.size() < sizeof...(Cols)) {
        throw std::runtime_error(
            std::format("db: query returned {} columns, expected {}", row.size(), sizeof...(Cols)));
    }
    return std::tuple<Cols...>{convert<Cols>(std::move(row.at(I)), I)...};
}
} // namespace detail

// Typed rows from a NullableResult: auto rows = db::typed<std::string, double, std::optional<int>>(raw);
// for (auto [name, total, count] : rows) ...
template<typename... Cols, typename ResultT>
auto typed(const ResultT& raw) -> std::vector<std::tuple<Cols...>> {
    std::vector<std::tuple<Cols...>> out;
    out.reserve(raw.size());
    for (const auto& row : raw) {
        out.push_back(detail::typed_row<Cols...>(row, std::index_sequence_for<Cols...>{}));
    }
    return out;
}

template<typename... Cols>
auto typed(std::vector<std::vector<std::optional<std::string>>>&& raw) -> std::vector<std::tuple<Cols...>> {
    std::vector<std::tuple<Cols...>> out;
    out.reserve(raw.size());
    for (auto& row : raw) {
        out.push_back(detail::typed_row_move<Cols...>(row, std::index_sequence_for<Cols...>{}));
    }
    return out;
}
} // namespace db
