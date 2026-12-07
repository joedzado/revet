#pragma once
// Ergonomic, allocation-minimal environment variable readers.
//
//   const auto host = web::env::str("APP_HOST", "localhost:3000");
//   const auto port = web::env::port("APP_PORT", 3000);
//   const auto debug = web::env::flag("APP_DEBUG", false);
//   const auto workers = web::env::num<int>("APP_WORKERS", 4);

#include <cctype>
#include <charconv>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>

namespace web::env {

[[nodiscard]] inline auto optional(const char* name) -> std::optional<std::string> {
    if (name == nullptr || *name == '\0') {
        return std::nullopt;
    }
    const char* v = std::getenv(name);
    if (v == nullptr || *v == '\0') {
        return std::nullopt;
    }
    return std::string(v);
}

[[nodiscard]] inline auto str(const char* name, std::string_view fallback = {}) -> std::string {
    if (auto v = optional(name)) {
        return std::move(*v);
    }
    return std::string(fallback);
}

[[nodiscard]] inline auto path(const char* name, const std::filesystem::path& fallback = {}) -> std::filesystem::path {
    if (auto v = optional(name)) {
        return std::filesystem::path(std::move(*v));
    }
    return fallback;
}

// Accepts 1/true/yes/on -> true, 0/false/no/off -> false (ASCII case-insensitive).
// Unset or unrecognized values return `fallback`.
[[nodiscard]] inline auto flag(const char* name, bool fallback = false) -> bool {
    const auto v = optional(name);
    if (!v) {
        return fallback;
    }
    std::string lower(*v);
    for (char& c : lower) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    if (lower == "1" || lower == "true" || lower == "yes" || lower == "on") {
        return true;
    }
    if (lower == "0" || lower == "false" || lower == "no" || lower == "off") {
        return false;
    }
    return fallback;
}

// Parses a full numeric string with std::from_chars; trailing junk or overflow returns `fallback`.
template<typename T>
    requires(std::is_integral_v<T> && !std::is_same_v<T, bool>)
[[nodiscard]] inline auto num(const char* name, T fallback) -> T {
    const auto v = optional(name);
    if (!v) {
        return fallback;
    }
    const std::string_view sv(*v);
    T parsed{};
    const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), parsed);
    if (ec != std::errc{} || ptr != sv.data() + sv.size()) {
        return fallback;
    }
    return parsed;
}

[[nodiscard]] inline auto port(const char* name, int fallback) -> int {
    const int p = num<int>(name, fallback);
    return (p > 0 && p < 65536) ? p : fallback;
}

} // namespace web::env
