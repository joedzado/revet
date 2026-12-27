#pragma once
// Lightweight per-request W3C Server-Timing span recorder.
// Zero cost when server_timing_middleware() is not active (single thread_local pointer check).

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <span>
#include <string_view>

namespace web {

namespace detail {
struct TimingEntry {
    static constexpr std::size_t k_max_name = 32;
    std::array<char, k_max_name> buf{};
    std::size_t len = 0;
    double dur_ms = 0.0;

    [[nodiscard]] auto name() const noexcept -> std::string_view {
        return {buf.data(), len};
    }
};

struct TimingContext {
    static constexpr std::size_t k_max_entries = 16;
    std::array<TimingEntry, k_max_entries> entries{};
    std::size_t count = 0;

    void add(std::string_view name, double dur_ms) noexcept {
        const std::size_t n = std::min(name.size(), TimingEntry::k_max_name);
        const std::string_view key(name.data(), n);
        for (auto& e : std::span(entries).first(count)) {
            if (e.name() == key) {
                e.dur_ms += dur_ms;
                return;
            }
        }
        if (count >= k_max_entries) {
            return;
        }
        auto& e = std::span(entries).subspan(count, 1).front();
        ++count;
        std::ranges::copy(key, e.buf.begin());
        e.len = n;
        e.dur_ms = dur_ms;
    }
};

inline auto active_timing_ctx() noexcept -> TimingContext*& {
    thread_local TimingContext* ctx = nullptr;
    return ctx;
}
} // namespace detail

inline void record_timing(std::string_view name, double dur_ms) noexcept {
    if (auto* const ctx = detail::active_timing_ctx(); ctx != nullptr && !name.empty()) {
        ctx->add(name, dur_ms);
    }
}

class TimingSpan {
public:
    explicit TimingSpan(std::string_view name) noexcept : name_(name), active_(detail::active_timing_ctx() != nullptr) {
        if (active_) {
            start_ = std::chrono::steady_clock::now();
        }
    }
    ~TimingSpan() noexcept {
        if (active_) {
            const auto elapsed =
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start_).count();
            record_timing(name_, elapsed);
        }
    }
    TimingSpan(const TimingSpan&) = delete;
    auto operator=(const TimingSpan&) -> TimingSpan& = delete;
    TimingSpan(TimingSpan&&) = delete;
    auto operator=(TimingSpan&&) -> TimingSpan& = delete;

private:
    std::string_view name_;
    std::chrono::steady_clock::time_point start_;
    bool active_ = false;
};

} // namespace web
