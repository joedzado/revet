#pragma once

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <format>
#include <mutex>
#include <print>
#include <string>
#include <string_view>
#include <unordered_map>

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
inline auto current_tag() -> std::string_view& {
    thread_local std::string_view tag = tags::FRAMEWORK;
    return tag;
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
    auto now = std::chrono::system_clock::now();
    return std::format("{:%Y-%m-%d %H:%M:%S}", now);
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
            out += std::format("\\x{:02x}", uc);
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

    std::string output = std::format("[{}] {} [{}] {}", timestamp(), level_name(lvl), sanitize(tag), sanitize(msg));
    const std::scoped_lock lock(log_mutex());
    std::println(stderr, "{}", output);
}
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

    static const std::unordered_map<std::string_view, Level> table = {
        {"debug", Level::DEBUG},
        {"info", Level::INFO},
        {"warn", Level::WARN},
        {"error", Level::ERROR},
    };
    if (const auto it = table.find(std::string_view(env_level)); it != table.end()) {
        set_level(it->second);
    }
}

// ── Logging API: Default (uses TU tag) ──────────────────────────────────────────

template<typename... Args>
inline void debug(std::format_string<Args...> fmt, Args&&... args) {
    if (!detail::enabled(Level::DEBUG)) {
        return;
    }
    detail::write_impl(Level::DEBUG, detail::current_tag(), std::format(fmt, std::forward<Args>(args)...));
}

template<typename... Args>
inline void info(std::format_string<Args...> fmt, Args&&... args) {
    if (!detail::enabled(Level::INFO)) {
        return;
    }
    detail::write_impl(Level::INFO, detail::current_tag(), std::format(fmt, std::forward<Args>(args)...));
}

template<typename... Args>
inline void warn(std::format_string<Args...> fmt, Args&&... args) {
    if (!detail::enabled(Level::WARN)) {
        return;
    }
    detail::write_impl(Level::WARN, detail::current_tag(), std::format(fmt, std::forward<Args>(args)...));
}

template<typename... Args>
inline void error(std::format_string<Args...> fmt, Args&&... args) {
    if (!detail::enabled(Level::ERROR)) {
        return;
    }
    detail::write_impl(Level::ERROR, detail::current_tag(), std::format(fmt, std::forward<Args>(args)...));
}

// Simple message versions
inline void debug(std::string_view msg) {
    detail::write_impl(Level::DEBUG, detail::current_tag(), msg);
}

inline void info(std::string_view msg) {
    detail::write_impl(Level::INFO, detail::current_tag(), msg);
}

inline void warn(std::string_view msg) {
    detail::write_impl(Level::WARN, detail::current_tag(), msg);
}

inline void error(std::string_view msg) {
    detail::write_impl(Level::ERROR, detail::current_tag(), msg);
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

// ── Per-translation-unit tag ──────────────────────────────────────────────────
// Use at file scope to tag all log calls in that TU:
//   static const log::TuTag LOG(log::tags::ROUTES);
struct TuTag {
    explicit TuTag(std::string_view tag) noexcept {
        detail::current_tag() = tag;
    }
};

} // namespace web::log

// `log::` for app code. glibc declares the math function ::log at global scope, where a namespace of the
// same name is an error, so there code outside app/routes (which codegen wraps) writes web::log::.
#ifndef __GLIBC__
namespace log = web::log;
#endif
