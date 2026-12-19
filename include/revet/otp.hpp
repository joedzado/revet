#pragma once
// Authenticator-app codes (TOTP, RFC 6238: SHA-1, 6 digits, 30 s) and a login throttle.
//
//   auto secret = web::otp::base32_decode(stored_base32);
//   static web::otp::ReplayGuard guard;                // one per account
//   if (!guard.verify(secret, code)) ...
//
//   static web::otp::Throttle throttle{5, std::chrono::minutes{15}};
//   if (throttle.locked(username)) return locked_page();
//   ok ? throttle.reset(username) : throttle.fail(username);

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <format>
#include <limits>
#include <list>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>

#include "crypto.hpp"
#include "hash.hpp"

namespace web::otp {

inline auto base32_decode(std::string_view text) -> std::string {
    // 0..31 = valid symbol, 0xFE = whitespace, 0xFD = '=', 0xFF = invalid
    static constexpr std::array<std::uint8_t, 256> kDec = [] constexpr -> std::array<std::uint8_t, 256> {
        std::array<std::uint8_t, 256> t{};
        t.fill(0xFFU);
        for (unsigned c = 'A'; c <= 'Z'; ++c) {
            t[c] = static_cast<std::uint8_t>(c - 'A');
        }
        for (unsigned c = 'a'; c <= 'z'; ++c) {
            t[c] = static_cast<std::uint8_t>(c - 'a');
        }
        for (unsigned c = '2'; c <= '7'; ++c) {
            t[c] = static_cast<std::uint8_t>((c - '2') + 26);
        }
        t[static_cast<unsigned>(' ')] = 0xFEU;
        t[static_cast<unsigned>('\t')] = 0xFEU;
        t[static_cast<unsigned>('\r')] = 0xFEU;
        t[static_cast<unsigned>('\n')] = 0xFEU;
        t[static_cast<unsigned>('=')] = 0xFDU;
        return t;
    }();
    std::string out;
    out.reserve((text.size() * 5) / 8);
    std::uint32_t buffer = 0;
    int bits = 0;
    bool seen_padding = false;
    for (const char raw : text) {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-constant-array-index)
        const std::uint8_t v = kDec[static_cast<unsigned char>(raw)];
        if (v < 32U) {
            if (seen_padding) {
                return {};
            }
            buffer = (buffer << 5U) | v;
            bits += 5;
            if (bits >= 8) {
                bits -= 8;
                out.push_back(static_cast<char>((buffer >> static_cast<unsigned>(bits)) & 0xFFU));
            }
        } else if (v == 0xFEU) {
            continue;
        } else if (v == 0xFDU) {
            seen_padding = true;
        } else {
            return {};
        }
    }
    return out;
}

// RFC 4648 base32 without padding, as authenticator apps expect in otpauth:// URLs.
inline auto base32_encode(std::string_view bytes) -> std::string {
    static constexpr std::string_view alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZ234567";
    const std::size_t n = bytes.size();
    if (n == 0) {
        return {};
    }
    const std::size_t out_len = ((n * 8) + 4) / 5;
    std::string out;
    // NOLINTBEGIN(cppcoreguidelines-pro-bounds-pointer-arithmetic,cppcoreguidelines-pro-bounds-avoid-unchecked-container-access)
    out.resize_and_overwrite(out_len, [&](char* dst, std::size_t /*cap*/) noexcept -> std::size_t {
        char* p = dst;
        std::size_t i = 0;
        while (i + 5 <= n) {
            const auto b0 = static_cast<std::uint64_t>(static_cast<unsigned char>(bytes[i]));
            const auto b1 = static_cast<std::uint64_t>(static_cast<unsigned char>(bytes[i + 1]));
            const auto b2 = static_cast<std::uint64_t>(static_cast<unsigned char>(bytes[i + 2]));
            const auto b3 = static_cast<std::uint64_t>(static_cast<unsigned char>(bytes[i + 3]));
            const auto b4 = static_cast<std::uint64_t>(static_cast<unsigned char>(bytes[i + 4]));
            const std::uint64_t v = (b0 << 32U) | (b1 << 24U) | (b2 << 16U) | (b3 << 8U) | b4;
            p[0] = alphabet[(v >> 35U) & 0x1FU];
            p[1] = alphabet[(v >> 30U) & 0x1FU];
            p[2] = alphabet[(v >> 25U) & 0x1FU];
            p[3] = alphabet[(v >> 20U) & 0x1FU];
            p[4] = alphabet[(v >> 15U) & 0x1FU];
            p[5] = alphabet[(v >> 10U) & 0x1FU];
            p[6] = alphabet[(v >> 5U) & 0x1FU];
            p[7] = alphabet[v & 0x1FU];
            p += 8;
            i += 5;
        }
        std::uint32_t buffer = 0;
        int bits = 0;
        for (; i < n; ++i) {
            buffer = (buffer << 8U) | static_cast<unsigned char>(bytes[i]);
            bits += 8;
            while (bits >= 5) {
                bits -= 5;
                *p++ = alphabet[(buffer >> static_cast<unsigned>(bits)) & 0x1FU];
            }
        }
        if (bits > 0) {
            *p++ = alphabet[(buffer << static_cast<unsigned>(5 - bits)) & 0x1FU];
        }
        return static_cast<std::size_t>(p - dst);
    });
    // NOLINTEND(cppcoreguidelines-pro-bounds-pointer-arithmetic,cppcoreguidelines-pro-bounds-avoid-unchecked-container-access)
    return out;
}

inline auto now_step(std::chrono::system_clock::time_point t = std::chrono::system_clock::now()) -> std::uint64_t {
    const auto secs = std::chrono::duration_cast<std::chrono::seconds>(t.time_since_epoch()).count();
    if (secs <= 0) {
        return 0;
    }
    return static_cast<std::uint64_t>(secs) / 30;
}

// 6 digits for the 30-second step `counter`. `secret` is raw bytes (base32_decode it first).
inline auto code(std::string_view secret, std::uint64_t counter) -> std::string {
    if (secret.empty()) {
        return {};
    }
    std::array<char, 8> message{};
    for (int i = 7; i >= 0; --i) {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-constant-array-index)
        message[static_cast<std::size_t>(i)] = static_cast<char>(counter & 0xFFU);
        counter >>= 8U;
    }
    const auto mac = hash::hmac_sha1(secret, std::string_view(message.data(), message.size()));
    const std::size_t offset = mac[19] & 0x0FU;
    // NOLINTBEGIN(cppcoreguidelines-pro-bounds-constant-array-index)
    const std::uint32_t value = ((static_cast<std::uint32_t>(mac[offset]) & 0x7FU) << 24U) |
                                (static_cast<std::uint32_t>(mac[offset + 1]) << 16U) |
                                (static_cast<std::uint32_t>(mac[offset + 2]) << 8U) |
                                static_cast<std::uint32_t>(mac[offset + 3]);
    // NOLINTEND(cppcoreguidelines-pro-bounds-constant-array-index)
    std::uint32_t digits = value % 1'000'000U;
    std::string out(6, '0');
    for (int i = 5; i >= 0; --i) {
        out[static_cast<std::size_t>(i)] = static_cast<char>('0' + (digits % 10U));
        digits /= 10U;
    }
    return out;
}

// The step `code` matches, allowing one step of clock drift either way; 0 if none.
inline auto matching_step(std::string_view secret, std::string_view submitted,
                          std::uint64_t now = now_step()) -> std::uint64_t {
    if (secret.empty() || submitted.size() != 6) {
        return 0;
    }
    const std::array<std::uint64_t, 3> steps = {
        now > 1 ? now - 1 : 0,
        now,
        now < std::numeric_limits<std::uint64_t>::max() ? now + 1 : 0,
    };
    std::uint64_t matched = 0;
    for (const std::uint64_t step : steps) {
        if (step == 0) {
            continue;
        }
        if (crypto::secure_eq(code(secret, step), submitted) && matched == 0) {
            matched = step;
        }
    }
    return matched;
}

// Accepts each code once: a code seen at or before the last accepted step is refused.
class ReplayGuard {
public:
    auto verify(std::string_view secret, std::string_view submitted, std::uint64_t now = now_step()) -> bool {
        const std::scoped_lock lock(mu_);
        const auto step = matching_step(secret, submitted, now);
        if (step == 0 || step <= last_) {
            return false;
        }
        last_ = step;
        return true;
    }

private:
    std::mutex mu_;
    std::uint64_t last_ = 0;
};

// After `max_failures` failures for a key, that key is locked for `lockout`.
class Throttle {
public:
    Throttle(int max_failures, std::chrono::seconds lockout) : max_(std::max(1, max_failures)), lockout_(lockout) {}

    auto locked(std::string_view key) -> bool {
        const std::scoped_lock lock(mu_);
        const auto it = index_.find(key);
        return it != index_.end() && it->second->until > std::chrono::steady_clock::now();
    }
    void fail(std::string_view key) {
        const std::scoped_lock lock(mu_);
        const auto now = std::chrono::steady_clock::now();
        if (const auto it = index_.find(key); it != index_.end()) {
            const auto node = it->second;
            node->last_seen = now;
            if (node->is_locked) {
                if (node->until > now) {
                    return; // already locked; preserve expiry ordering in locked_lru_
                }
                node->is_locked = false;
                node->failures = 0;
                unlocked_lru_.splice(unlocked_lru_.begin(), locked_lru_, node);
            } else {
                unlocked_lru_.splice(unlocked_lru_.begin(), unlocked_lru_, node);
            }
            if (++node->failures >= max_) {
                node->until = now + lockout_;
                node->failures = 0;
                node->is_locked = true;
                locked_lru_.splice(locked_lru_.begin(), unlocked_lru_, node);
            }
            return;
        }

        evict_if_full(now);
        Entry e{.key = std::string(key), .failures = 1, .until = {}, .last_seen = now, .is_locked = false};
        if (e.failures >= max_) {
            e.until = now + lockout_;
            e.failures = 0;
            e.is_locked = true;
            locked_lru_.push_front(std::move(e));
            index_.emplace(locked_lru_.front().key, locked_lru_.begin());
        } else {
            unlocked_lru_.push_front(std::move(e));
            index_.emplace(unlocked_lru_.front().key, unlocked_lru_.begin());
        }
    }
    void reset(std::string_view key) {
        const std::scoped_lock lock(mu_);
        const auto it = index_.find(key);
        if (it == index_.end()) {
            return;
        }
        const auto node = it->second;
        const bool was_locked = node->is_locked;
        index_.erase(it);
        if (was_locked) {
            locked_lru_.erase(node);
        } else {
            unlocked_lru_.erase(node);
        }
    }

private:
    static constexpr std::size_t k_max_entries = 10000;

    struct Entry {
        std::string key;
        int failures = 0;
        std::chrono::steady_clock::time_point until;
        std::chrono::steady_clock::time_point last_seen;
        bool is_locked = false;
    };

    void evict_if_full(std::chrono::steady_clock::time_point now) {
        // Drop any expired lockouts from the tail (locked_lru_ is ordered by expiry).
        while (!locked_lru_.empty() && locked_lru_.back().until <= now) {
            index_.erase(locked_lru_.back().key);
            locked_lru_.pop_back();
        }
        // Drop idle unlocked entries from the tail.
        while (index_.size() >= k_max_entries && !unlocked_lru_.empty() &&
               (now - unlocked_lru_.back().last_seen) >= lockout_) {
            index_.erase(unlocked_lru_.back().key);
            unlocked_lru_.pop_back();
        }
        // Hard cap: evict oldest unlocked entry first; only evict an active lockout if every slot is locked.
        while (index_.size() >= k_max_entries) {
            if (!unlocked_lru_.empty()) {
                index_.erase(unlocked_lru_.back().key);
                unlocked_lru_.pop_back();
            } else if (!locked_lru_.empty()) {
                index_.erase(locked_lru_.back().key);
                locked_lru_.pop_back();
            } else {
                break;
            }
        }
    }

    struct SvHash {
        using is_transparent = void;
        auto operator()(std::string_view s) const noexcept -> std::size_t {
            return std::hash<std::string_view>{}(s);
        }
    };

    std::mutex mu_;
    int max_;
    std::chrono::seconds lockout_;
    std::list<Entry> unlocked_lru_;
    std::list<Entry> locked_lru_;
    std::unordered_map<std::string_view, std::list<Entry>::iterator, SvHash, std::equal_to<>> index_;
};

} // namespace web::otp
