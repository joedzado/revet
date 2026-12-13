#pragma once
// Dates and times as apps show them: local calendar days, ISO dates, "3 h ago".
// Times are Unix epoch milliseconds (int64) unless a type says otherwise.

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <format>
#include <optional>
#include <string>
#include <string_view>

namespace revet::time {

inline auto now_ms() -> int64_t {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
        .count();
}

namespace detail {
inline auto floor_div_1000(int64_t ms) -> int64_t {
    int64_t sec = ms / 1000;
    if (ms % 1000 < 0) {
        --sec;
    }
    return sec;
}
} // namespace detail

// Local broken-down time (honours TZ).
inline auto local_tm(int64_t ms) -> std::tm {
    const auto t = static_cast<std::time_t>(detail::floor_div_1000(ms));
    std::tm out{};
    if (localtime_r(&t, &out) == nullptr) {
        return std::tm{};
    }
    return out;
}

inline auto utc_tm(int64_t ms) -> std::tm {
    const auto t = static_cast<std::time_t>(detail::floor_div_1000(ms));
    std::tm out{};
    if (gmtime_r(&t, &out) == nullptr) {
        return std::tm{};
    }
    return out;
}

// strftime over local time: format_local(ms, "%H:%M") -> "07:05".
inline auto format_local(int64_t ms, const char* fmt) -> std::string {
    const std::tm tm = local_tm(ms);
    std::array<char, 128> buf{};
    const size_t n = std::strftime(buf.data(), buf.size(), fmt, &tm);
    return {buf.data(), n};
}

// Seconds east of UTC in effect at that instant (DST-aware).
inline auto utc_offset_s(int64_t ms) -> long {
    return local_tm(ms).tm_gmtoff;
}

// "2026-11-08"
inline auto iso_date(std::chrono::year_month_day d) -> std::string {
    const int y = static_cast<int>(d.year());
    const unsigned m = static_cast<unsigned>(d.month());
    const unsigned day = static_cast<unsigned>(d.day());
    if (y >= 0 && y <= 9999 && m <= 99 && day <= 99) {
        std::string out(10, '0');
        out[0] = static_cast<char>('0' + ((y / 1000) % 10));
        out[1] = static_cast<char>('0' + ((y / 100) % 10));
        out[2] = static_cast<char>('0' + ((y / 10) % 10));
        out[3] = static_cast<char>('0' + (y % 10));
        out[4] = '-';
        out[5] = static_cast<char>('0' + (m / 10));
        out[6] = static_cast<char>('0' + (m % 10));
        out[7] = '-';
        out[8] = static_cast<char>('0' + (day / 10));
        out[9] = static_cast<char>('0' + (day % 10));
        return out;
    }
    return std::format("{:04}-{:02}-{:02}", y, m, day);
}

// The local calendar day containing `ms`.
inline auto local_day(int64_t ms) -> std::chrono::year_month_day {
    const std::tm tm = local_tm(ms);
    return std::chrono::year{tm.tm_year + 1900} / std::chrono::month{static_cast<unsigned>(tm.tm_mon + 1)} /
           std::chrono::day{static_cast<unsigned>(tm.tm_mday)};
}

inline auto today() -> std::chrono::year_month_day {
    return local_day(now_ms());
}

// Today as "YYYY-MM-DD", local time.
inline auto today_iso() -> std::string {
    return iso_date(today());
}

// Parses "YYYY-MM-DD" (anything after the date, like "T12:00:00Z", is ignored). Rejects 2026-02-30.
inline auto parse_date(std::string_view s) -> std::optional<std::chrono::year_month_day> {
    if (s.size() < 10 || s[4] != '-' || s[7] != '-') {
        return std::nullopt;
    }
    const auto d0 = static_cast<unsigned>(static_cast<unsigned char>(s[0] - '0'));
    const auto d1 = static_cast<unsigned>(static_cast<unsigned char>(s[1] - '0'));
    const auto d2 = static_cast<unsigned>(static_cast<unsigned char>(s[2] - '0'));
    const auto d3 = static_cast<unsigned>(static_cast<unsigned char>(s[3] - '0'));
    const auto m0 = static_cast<unsigned>(static_cast<unsigned char>(s[5] - '0'));
    const auto m1 = static_cast<unsigned>(static_cast<unsigned char>(s[6] - '0'));
    const auto day0 = static_cast<unsigned>(static_cast<unsigned char>(s[8] - '0'));
    const auto day1 = static_cast<unsigned>(static_cast<unsigned char>(s[9] - '0'));
    if ((d0 | d1 | d2 | d3 | m0 | m1 | day0 | day1) > 9U &&
        (d0 > 9U || d1 > 9U || d2 > 9U || d3 > 9U || m0 > 9U || m1 > 9U || day0 > 9U || day1 > 9U)) {
        return std::nullopt;
    }
    const int y = static_cast<int>((d0 * 1000U) + (d1 * 100U) + (d2 * 10U) + d3);
    const unsigned m = (m0 * 10U) + m1;
    const unsigned d = (day0 * 10U) + day1;
    const std::chrono::year_month_day ymd{std::chrono::year{y}, std::chrono::month{m}, std::chrono::day{d}};
    if (!ymd.ok()) {
        return std::nullopt;
    }
    return ymd;
}

// Whole days from a to b (negative if b is earlier).
inline auto days_between(std::chrono::year_month_day a, std::chrono::year_month_day b) -> int {
    return static_cast<int>((std::chrono::sys_days{b} - std::chrono::sys_days{a}).count());
}

namespace detail {
inline auto format_ago_unit(uint64_t n, std::string_view suffix) -> std::string {
    std::string out;
    out.resize_and_overwrite(20 + suffix.size(), [n, suffix](char* buf, std::size_t /*cap*/) noexcept -> std::size_t {
        // NOLINTBEGIN(cppcoreguidelines-pro-bounds-pointer-arithmetic)
        const auto [ptr, ec] = std::to_chars(buf, buf + 20, n);
        if (ec != std::errc{}) {
            return 0;
        }
        std::memcpy(ptr, suffix.data(), suffix.size());
        return static_cast<std::size_t>((ptr - buf) + static_cast<std::ptrdiff_t>(suffix.size()));
        // NOLINTEND(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    });
    return out;
}
} // namespace detail

// How long ago, coarsely: "just now", "12 min ago", "5 h ago", "3 days ago", "4 months ago", "2 years ago".
// A time in the future reads "just now".
inline auto ago(int64_t ms, int64_t now = now_ms()) -> std::string {
    if (ms >= now) {
        return "just now";
    }
    const auto diff_ms = static_cast<uint64_t>(now) - static_cast<uint64_t>(ms);
    const uint64_t s = diff_ms / 1000;
    if (s < 90) {
        return "just now";
    }
    if (s < static_cast<uint64_t>(90 * 60)) {
        return detail::format_ago_unit(s / 60, " min ago");
    }
    if (s < static_cast<uint64_t>(48 * 3600)) {
        return detail::format_ago_unit(s / 3600, " h ago");
    }
    const uint64_t days = s / 86400;
    if (days < 60) {
        return detail::format_ago_unit(days, " days ago");
    }
    if (days < 730) {
        return detail::format_ago_unit(days / 30, " months ago");
    }
    return detail::format_ago_unit(days / 365, " years ago");
}

// ago() for a calendar date: "today", "yesterday", "3 days ago", "4 months ago", ...
inline auto ago(std::chrono::year_month_day day, std::chrono::year_month_day ref = today()) -> std::string {
    const int days = days_between(day, ref);
    if (days <= 0) {
        return "today";
    }
    if (days == 1) {
        return "yesterday";
    }
    if (days < 60) {
        return detail::format_ago_unit(static_cast<uint64_t>(days), " days ago");
    }
    if (days < 730) {
        return detail::format_ago_unit(static_cast<uint64_t>(days) / 30, " months ago");
    }
    return detail::format_ago_unit(static_cast<uint64_t>(days) / 365, " years ago");
}

} // namespace revet::time
