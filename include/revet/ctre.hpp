#pragma once
// Thin convenience helpers over Hana Dusíková's CTRE (see THIRD_PARTY_LICENSES).
#include <array>
#include <cctype>
#include <ctre.hpp>
#include <string>
#include <string_view>

namespace revet::regex {

namespace detail {
template<typename Fn>
[[nodiscard]] inline auto with_ascii_lower(std::string_view sv, Fn&& fn) -> decltype(auto) {
    if (sv.size() <= 256) {
        std::array<char, 256> buf{};
        for (size_t i = 0; i < sv.size(); ++i) {
            buf[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(sv[i])));
        }
        return fn(std::string_view(buf.data(), sv.size()));
    }
    std::string tmp(sv.size(), '\0');
    for (size_t i = 0; i < sv.size(); ++i) {
        tmp[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(sv[i])));
    }
    return fn(std::string_view(tmp));
}
} // namespace detail

// Case-sensitive compile-time search/match.
template<ctll::fixed_string Pattern>
[[nodiscard]] inline auto search(std::string_view sv) -> bool {
    return static_cast<bool>(ctre::search<Pattern>(sv));
}

template<ctll::fixed_string Pattern>
[[nodiscard]] inline auto match(std::string_view sv) -> bool {
    return static_cast<bool>(ctre::match<Pattern>(sv));
}

// ASCII case-insensitive compile-time search/match (pattern must be lowercase; zero heap alloc for <= 256 bytes).
template<ctll::fixed_string LowerPattern>
[[nodiscard]] inline auto icase_search(std::string_view sv) -> bool {
    return detail::with_ascii_lower(sv, [](std::string_view lower) -> bool {
        return static_cast<bool>(ctre::search<LowerPattern>(lower));
    });
}

template<ctll::fixed_string LowerPattern>
[[nodiscard]] inline auto icase_match(std::string_view sv) -> bool {
    return detail::with_ascii_lower(sv, [](std::string_view lower) -> bool {
        return static_cast<bool>(ctre::match<LowerPattern>(lower));
    });
}

} // namespace revet::regex
