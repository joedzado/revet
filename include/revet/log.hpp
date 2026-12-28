#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <concepts>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <format>
#include <mutex>
#include <source_location>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>

#include "detail/stderr.hpp"

namespace web::log {

// ── Tag Registry ──────────────────────────────────────────────────────────────

namespace tags {
constexpr std::string_view FRAMEWORK = "framework";
constexpr std::string_view ROUTES = "routes";
constexpr std::string_view DB = "db";
constexpr std::string_view APP = "app";
} // namespace tags

// ── Level Enum ────────────────────────────────────────────────────────────────

enum class Level : unsigned char {
    DEBUG,
    INFO,
    WARN,
    ERROR,
};

// ── Internal Implementation ───────────────────────────────────────────────────

namespace detail {
inline auto log_mutex() -> std::mutex& {
    static std::mutex mu;
    return mu;
}
inline auto current_level() -> std::atomic<Level>& {
    static std::atomic<Level> level{Level::INFO};
    return level;
}
inline auto enabled(Level lvl) -> bool {
    return lvl >= current_level().load(std::memory_order_relaxed);
}

inline auto level_name(Level lvl) -> std::string_view {
    switch (lvl) {
        case Level::DEBUG:
            return "DEBUG";
        case Level::INFO:
            return "INFO";
        case Level::WARN:
            return "WARN";
        case Level::ERROR:
            return "ERROR";
    }
    return "UNKNOWN";
}

inline auto timestamp() -> std::string {
    const std::time_t t = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
    std::tm utc{};
#ifdef _WIN32
    gmtime_s(&utc, &t);
#else
    gmtime_r(&t, &utc);
#endif
    char buf[24];
    const int n = std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d:%02d", utc.tm_year + 1900,
                                utc.tm_mon + 1, utc.tm_mday, utc.tm_hour, utc.tm_min, utc.tm_sec);
    return n > 0 ? std::string(buf, static_cast<std::size_t>(n)) : std::string{};
}

inline auto needs_sanitize(std::string_view text) noexcept -> bool {
    for (const char c : text) {
        const auto uc = static_cast<unsigned char>(c);
        if (uc < 0x20U || uc == 0x7fU) {
            return true;
        }
    }
    return false;
}

inline auto sanitize(std::string_view text) -> std::string {
    std::string out;
    out.reserve(text.size());
    for (const char c : text) {
        const auto uc = static_cast<unsigned char>(c);
        if (c == '\n') {
            out += "\\n";
        } else if (c == '\r') {
            out += "\\r";
        } else if (c == '\t') {
            out += "\\t";
        } else if (uc < 0x20U || uc == 0x7fU) {
            static constexpr char kHex[] = "0123456789abcdef";
            out += "\\x";
            out += kHex[uc >> 4U];
            out += kHex[uc & 0x0fU];
        } else {
            out += c;
        }
    }
    return out;
}

inline void write_impl(Level lvl, std::string_view tag, std::string_view msg) {
    if (!enabled(lvl)) {
        return;
    }

    std::string tag_buf;
    std::string msg_buf;
    const std::string_view safe_tag = needs_sanitize(tag) ? std::string_view(tag_buf = sanitize(tag)) : tag;
    const std::string_view safe_msg = needs_sanitize(msg) ? std::string_view(msg_buf = sanitize(msg)) : msg;
    const std::string ts = timestamp();
    const std::string_view lvl_sv = level_name(lvl);
    std::string output;
    output.reserve(ts.size() + lvl_sv.size() + safe_tag.size() + safe_msg.size() + 7);
    output += '[';
    output += ts;
    output += "] ";
    output += lvl_sv;
    output += " [";
    output += safe_tag;
    output += "] ";
    output += safe_msg;
    const std::scoped_lock lock(log_mutex());
    revet::detail::report(output);
}

// Where each TuTag stands. Generated code joins many route files into one, so a log call belongs to the nearest
// tag above it in its file. Entries are only added, and are complete before `count` covers them.
struct TagSite {
    const char* file = nullptr;
    std::uint_least32_t line = 0;
    std::string_view tag;
};
struct TagSites {
    std::mutex adding;
    std::atomic<std::size_t> count{0};
    std::array<TagSite, 1024> sites{};
};
inline auto tag_sites() -> TagSites& {
    static TagSites all;
    return all;
}
inline auto tag_at(const std::source_location& where) -> std::string_view {
    const TagSites& all = tag_sites();
    const TagSite* best = nullptr;
    for (std::size_t i = 0; i < all.count.load(std::memory_order_acquire); ++i) {
        const TagSite& s = all.sites.at(i);
        if (s.line <= where.line() && (best == nullptr || s.line >= best->line) &&
            (s.file == where.file_name() || std::strcmp(s.file, where.file_name()) == 0)) {
            best = &s;
        }
    }
    return best != nullptr ? best->tag : tags::FRAMEWORK;
}

// A checked format string that also remembers where the call was written.
template<typename... Args>
struct Format {
    std::format_string<Args...> text;
    std::source_location where;

    // NOLINTBEGIN(*-explicit-constructor): implicit on purpose, so log::info("...", x) works
    template<typename S>
        requires std::convertible_to<const S&, std::string_view>
    consteval Format(const S& s, std::source_location at = std::source_location::current()) : text(s), where(at) {}
    Format(std::format_string<Args...> s, std::source_location at = std::source_location::current())
        : text(s), where(at) {}
    // NOLINTEND(*-explicit-constructor)
};
} // namespace detail

// ── Public Control API ─────────────────────────────────────────────────────────

inline void set_level(Level lvl) {
    detail::current_level().store(lvl, std::memory_order_relaxed);
}

inline auto get_level() -> Level {
    return detail::current_level().load(std::memory_order_relaxed);
}

inline void init_from_env() {
    const char* env_level = std::getenv("LOG_LEVEL");
    if (env_level == nullptr) {
        return;
    }
    const std::string_view sv(env_level);
    auto ieq = [](std::string_view a, std::string_view b) noexcept -> bool {
        if (a.size() != b.size()) {
            return false;
        }
        for (std::size_t i = 0; i < a.size(); ++i) {
            const auto ca = static_cast<unsigned char>(a[i]);
            const auto cb = static_cast<unsigned char>(b[i]);
            if (((ca >= 'A' && ca <= 'Z') ? (ca | 0x20U) : ca) != cb) {
                return false;
            }
        }
        return true;
    };
    if (ieq(sv, "debug")) {
        set_level(Level::DEBUG);
    } else if (ieq(sv, "info")) {
        set_level(Level::INFO);
    } else if (ieq(sv, "warn")) {
        set_level(Level::WARN);
    } else if (ieq(sv, "error")) {
        set_level(Level::ERROR);
    }
}

// ── Logging API: Default (uses TU tag) ──────────────────────────────────────────

template<typename... Args>
inline void debug(detail::Format<std::type_identity_t<Args>...> fmt, Args&&... args) {
    if (!detail::enabled(Level::DEBUG)) {
        return;
    }
    detail::write_impl(Level::DEBUG, detail::tag_at(fmt.where), std::format(fmt.text, std::forward<Args>(args)...));
}

template<typename... Args>
inline void info(detail::Format<std::type_identity_t<Args>...> fmt, Args&&... args) {
    if (!detail::enabled(Level::INFO)) {
        return;
    }
    detail::write_impl(Level::INFO, detail::tag_at(fmt.where), std::format(fmt.text, std::forward<Args>(args)...));
}

template<typename... Args>
inline void warn(detail::Format<std::type_identity_t<Args>...> fmt, Args&&... args) {
    if (!detail::enabled(Level::WARN)) {
        return;
    }
    detail::write_impl(Level::WARN, detail::tag_at(fmt.where), std::format(fmt.text, std::forward<Args>(args)...));
}

template<typename... Args>
inline void error(detail::Format<std::type_identity_t<Args>...> fmt, Args&&... args) {
    if (!detail::enabled(Level::ERROR)) {
        return;
    }
    detail::write_impl(Level::ERROR, detail::tag_at(fmt.where), std::format(fmt.text, std::forward<Args>(args)...));
}

// Simple message versions
inline void debug(std::string_view msg, std::source_location where = std::source_location::current()) {
    if (detail::enabled(Level::DEBUG)) {
        detail::write_impl(Level::DEBUG, detail::tag_at(where), msg);
    }
}

inline void info(std::string_view msg, std::source_location where = std::source_location::current()) {
    if (detail::enabled(Level::INFO)) {
        detail::write_impl(Level::INFO, detail::tag_at(where), msg);
    }
}

inline void warn(std::string_view msg, std::source_location where = std::source_location::current()) {
    if (detail::enabled(Level::WARN)) {
        detail::write_impl(Level::WARN, detail::tag_at(where), msg);
    }
}

inline void error(std::string_view msg, std::source_location where = std::source_location::current()) {
    if (detail::enabled(Level::ERROR)) {
        detail::write_impl(Level::ERROR, detail::tag_at(where), msg);
    }
}

// ── Logging API: Explicit Tag with simple message ────────────────────────────────

template<const std::string_view& Tag>
inline void debug(std::string_view msg) {
    detail::write_impl(Level::DEBUG, Tag, msg);
}

template<const std::string_view& Tag>
inline void info(std::string_view msg) {
    detail::write_impl(Level::INFO, Tag, msg);
}

template<const std::string_view& Tag>
inline void warn(std::string_view msg) {
    detail::write_impl(Level::WARN, Tag, msg);
}

template<const std::string_view& Tag>
inline void error(std::string_view msg) {
    detail::write_impl(Level::ERROR, Tag, msg);
}

// ── Logging API: Explicit Tag with formatting ──────────────────────────────────

template<const std::string_view& Tag, typename... Args>
    requires(sizeof...(Args) > 0) // Require at least one arg to avoid ambiguity with simple string_view version
inline void debug(std::format_string<Args...> fmt, Args&&... args) {
    if (!detail::enabled(Level::DEBUG)) {
        return;
    }
    // NOLINTNEXTLINE(readability-redundant-parentheses): false positive on the reference template argument
    detail::write_impl(Level::DEBUG, Tag, std::format(fmt, std::forward<Args>(args)...));
}

template<const std::string_view& Tag, typename... Args>
    requires(sizeof...(Args) > 0)
inline void info(std::format_string<Args...> fmt, Args&&... args) {
    if (!detail::enabled(Level::INFO)) {
        return;
    }
    // NOLINTNEXTLINE(readability-redundant-parentheses): false positive on the reference template argument
    detail::write_impl(Level::INFO, Tag, std::format(fmt, std::forward<Args>(args)...));
}

template<const std::string_view& Tag, typename... Args>
    requires(sizeof...(Args) > 0)
inline void warn(std::format_string<Args...> fmt, Args&&... args) {
    if (!detail::enabled(Level::WARN)) {
        return;
    }
    // NOLINTNEXTLINE(readability-redundant-parentheses): false positive on the reference template argument
    detail::write_impl(Level::WARN, Tag, std::format(fmt, std::forward<Args>(args)...));
}

template<const std::string_view& Tag, typename... Args>
    requires(sizeof...(Args) > 0)
inline void error(std::format_string<Args...> fmt, Args&&... args) {
    if (!detail::enabled(Level::ERROR)) {
        return;
    }
    // NOLINTNEXTLINE(readability-redundant-parentheses): false positive on the reference template argument
    detail::write_impl(Level::ERROR, Tag, std::format(fmt, std::forward<Args>(args)...));
}

// ── Per-file tag ──────────────────────────────────────────────────────────────
// Use at file scope to tag the log calls below it in that file, on every thread:
//   static const log::TuTag LOG(log::tags::ROUTES);
struct TuTag {
    explicit TuTag(std::string_view tag, std::source_location at = std::source_location::current()) {
        auto& all = detail::tag_sites();
        const std::scoped_lock lock(all.adding);
        const std::size_t n = all.count.load(std::memory_order_relaxed);
        if (n < all.sites.size()) { // past that, lines keep the tag of an earlier site or the default
            all.sites.at(n) = {.file = at.file_name(), .line = at.line(), .tag = tag};
            all.count.store(n + 1, std::memory_order_release);
        }
    }
};

} // namespace web::log

// `log::` for app code. glibc declares the math function ::log at global scope, where a namespace of the
// same name is an error, so there code outside app/routes (which codegen wraps) writes web::log::.
#ifndef __GLIBC__
namespace log = web::log;
#endif

namespace web {
struct Status;
namespace detail {
auto status_to_string(const Status& s) -> std::string;
} // namespace detail
} // namespace web

template<>
struct std::formatter<web::Status> : std::formatter<std::string> {
    auto format(const web::Status& s, auto& ctx) const {
        return std::formatter<std::string>::format(web::detail::status_to_string(s), ctx);
    }
};
