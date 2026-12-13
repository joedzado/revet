#pragma once
// Hashes libsodium doesn't have, for interop only: SHA-1 (TOTP, legacy APIs) and MD5 (checksums,
// Rails/Postgres md5()). Neither is safe for passwords or signatures; use crypto.hpp for those.

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <openssl/evp.h>
#include <stdexcept>
#include <string>
#include <string_view>

namespace web::hash {

using Sha1Digest = std::array<std::uint8_t, 20>;

namespace detail {

struct EvpCtxDeleter {
    void operator()(EVP_MD_CTX* ctx) const noexcept {
        EVP_MD_CTX_free(ctx);
    }
};

inline auto thread_evp_ctx() -> EVP_MD_CTX* {
    thread_local const std::unique_ptr<EVP_MD_CTX, EvpCtxDeleter> ctx(EVP_MD_CTX_new());
    return ctx.get();
}

} // namespace detail

// NOLINTBEGIN(cppcoreguidelines-pro-bounds-pointer-arithmetic,cppcoreguidelines-pro-type-reinterpret-cast,cppcoreguidelines-pro-bounds-avoid-unchecked-container-access,cppcoreguidelines-pro-bounds-constant-array-index)
template<std::size_t N>
inline auto hex(const std::array<std::uint8_t, N>& bytes) -> std::string {
    static constexpr std::array<char, 16> kHex = {'0', '1', '2', '3', '4', '5', '6', '7',
                                                  '8', '9', 'a', 'b', 'c', 'd', 'e', 'f'};
    std::string out(N * 2, '\0');
    char* p = out.data();
    for (const auto b : bytes) {
        *p++ = kHex[static_cast<unsigned>(b) >> 4U];
        *p++ = kHex[static_cast<unsigned>(b) & 0x0FU];
    }
    return out;
}

inline auto sha1(std::string_view message) -> Sha1Digest {
    Sha1Digest out{};
    EVP_MD_CTX* ctx = detail::thread_evp_ctx();
    unsigned int out_len = 0;
    if (ctx == nullptr || EVP_DigestInit_ex(ctx, EVP_sha1(), nullptr) != 1 ||
        EVP_DigestUpdate(ctx, message.data(), message.size()) != 1 ||
        EVP_DigestFinal_ex(ctx, out.data(), &out_len) != 1) {
        throw std::runtime_error("SHA-1 digest failed");
    }
    return out;
}

inline void secure_wipe(std::string& s) {
    volatile char* p = s.data();
    for (std::size_t i = 0; i < s.size(); ++i) {
        p[i] = '\0';
    }
}

inline void secure_wipe_bytes(void* data, std::size_t n) noexcept {
    auto* p = static_cast<volatile unsigned char*>(data);
    for (std::size_t i = 0; i < n; ++i) {
        p[i] = 0;
    }
}

inline auto hmac_sha1(std::string_view key, std::string_view message) -> Sha1Digest {
    std::array<std::uint8_t, 64> key_block{};
    if (key.size() > 64) {
        const auto hashed = sha1(key);
        std::memcpy(key_block.data(), hashed.data(), hashed.size());
    } else if (!key.empty()) {
        std::memcpy(key_block.data(), key.data(), key.size());
    }
    std::array<std::uint8_t, 64> ipad{};
    std::array<std::uint8_t, 64> opad{};
    for (std::size_t i = 0; i < 64; ++i) {
        ipad[i] = static_cast<std::uint8_t>(key_block[i] ^ 0x36U);
        opad[i] = static_cast<std::uint8_t>(key_block[i] ^ 0x5CU);
    }

    Sha1Digest inner_hash{};
    Sha1Digest result{};
    EVP_MD_CTX* ctx = detail::thread_evp_ctx();
    unsigned int out_len = 0;
    const bool ok = ctx != nullptr && EVP_DigestInit_ex(ctx, EVP_sha1(), nullptr) == 1 &&
                    EVP_DigestUpdate(ctx, ipad.data(), ipad.size()) == 1 &&
                    (message.empty() || EVP_DigestUpdate(ctx, message.data(), message.size()) == 1) &&
                    EVP_DigestFinal_ex(ctx, inner_hash.data(), &out_len) == 1 &&
                    EVP_DigestInit_ex(ctx, EVP_sha1(), nullptr) == 1 &&
                    EVP_DigestUpdate(ctx, opad.data(), opad.size()) == 1 &&
                    EVP_DigestUpdate(ctx, inner_hash.data(), inner_hash.size()) == 1 &&
                    EVP_DigestFinal_ex(ctx, result.data(), &out_len) == 1;

    secure_wipe_bytes(key_block.data(), key_block.size());
    secure_wipe_bytes(ipad.data(), ipad.size());
    secure_wipe_bytes(opad.data(), opad.size());
    secure_wipe_bytes(inner_hash.data(), inner_hash.size());
    if (!ok) {
        throw std::runtime_error("HMAC-SHA1 failed");
    }
    return result;
}

// Lowercase hex MD5, as Postgres md5() prints it.
inline auto md5_hex(std::string_view text) -> std::string {
    std::array<std::uint8_t, 16> digest{};
    EVP_MD_CTX* ctx = detail::thread_evp_ctx();
    unsigned int out_len = 0;
    if (ctx == nullptr || EVP_DigestInit_ex(ctx, EVP_md5(), nullptr) != 1 ||
        EVP_DigestUpdate(ctx, text.data(), text.size()) != 1 || EVP_DigestFinal_ex(ctx, digest.data(), &out_len) != 1) {
        throw std::runtime_error("MD5 digest failed");
    }
    return hex(digest);
}

inline auto sha1_hex(std::string_view message) -> std::string {
    return hex(sha1(message));
}
// NOLINTEND(cppcoreguidelines-pro-bounds-pointer-arithmetic,cppcoreguidelines-pro-type-reinterpret-cast,cppcoreguidelines-pro-bounds-avoid-unchecked-container-access,cppcoreguidelines-pro-bounds-constant-array-index)

} // namespace web::hash
