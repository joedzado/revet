#pragma once
// Thin convenience helpers over sceptre compile-time regexes.
#include <array>
#include <cctype>
#include <sceptre.hpp>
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
template<sceptre::FixedString Pattern>
[[nodiscard]] inline auto search(std::string_view sv) -> bool {
    return static_cast<bool>(sceptre::search<Pattern>(sv));
}

template<sceptre::FixedString Pattern>
[[nodiscard]] inline auto match(std::string_view sv) -> bool {
    return static_cast<bool>(sceptre::match<Pattern>(sv));
}

// ASCII case-insensitive compile-time search/match (pattern must be lowercase; zero heap alloc for <= 256 bytes).
template<sceptre::FixedString LowerPattern>
[[nodiscard]] inline auto icase_search(std::string_view sv) -> bool {
    return detail::with_ascii_lower(sv, [](std::string_view lower) -> bool {
        return static_cast<bool>(sceptre::search<LowerPattern>(lower));
    });
}

template<sceptre::FixedString LowerPattern>
[[nodiscard]] inline auto icase_match(std::string_view sv) -> bool {
    return detail::with_ascii_lower(sv, [](std::string_view lower) -> bool {
        return static_cast<bool>(sceptre::match<LowerPattern>(lower));
    });
}

} // namespace revet::regex
