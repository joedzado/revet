#pragma once
#include <array>
#include <cstddef>
#include <string_view>

// ── i18n:: compile-time string table ──────────────────────────────────────────
//
// Locale is set once per request via i18n::set_locale(name) in middleware.
// Str<N> is a constexpr array of N translations indexed by locale.
// operator string_view() makes it drop-in wherever a string is expected:
//   html::h1{i18n::page_home_h1}   // no locale argument needed

namespace i18n {

namespace detail {
// The current request's locale, as an index into the generated locale list.
// Note: thread_local works for sync handlers; async coroutine propagation across
// threads requires web.hpp integration.
inline auto locale_idx() -> int& {
    thread_local int idx = 0;
    return idx;
}
} // namespace detail

template<int N>
struct Str {
    static_assert(N > 0, "i18n::Str requires at least one locale");
    std::array<std::string_view, static_cast<std::size_t>(N)> data;
    [[nodiscard]] auto get() const -> std::string_view {
        const int idx = detail::locale_idx();
        const auto safe = (idx >= 0 && idx < N) ? static_cast<std::size_t>(idx) : std::size_t{0};
        return data.at(safe);
    }
    // NOLINTBEGIN(*-explicit-constructor): implicit on purpose, translated strings are passed directly as text
    operator std::string_view() const {
        // NOLINTEND(*-explicit-constructor)
        return get();
    }
};

// set_locale(name) and the Locale enum are generated per-project in i18n.hpp.

} // namespace i18n
