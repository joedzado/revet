#pragma once
#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <format>
#include <optional>
#include <revet/crypto.hpp>
#include <revet/web.hpp>
#include <unistd.h>

namespace uploads {

using FileValidator = std::function<bool(web::UploadedFile&)>;

namespace detail {

inline void remove_all_files(const std::vector<web::UploadedFile>& files) {
    for (const auto& f : files) {
        std::error_code ec;
        std::filesystem::remove(f.path, ec);
    }
}

inline auto atomic_move(const std::filesystem::path& from, const std::filesystem::path& to) -> bool {
    std::error_code ec;
    std::filesystem::rename(from, to, ec);
    if (!ec) {
        return true;
    }
    auto tmpl = (to.parent_path() / ".revet_upload_tmp_XXXXXX").string();
    const int fd = ::mkstemp(tmpl.data());
    if (fd < 0) {
        return false;
    }
    ::close(fd);
    const std::filesystem::path tmp(tmpl);
    std::filesystem::copy_file(from, tmp, std::filesystem::copy_options::overwrite_existing, ec);
    if (ec) {
        std::filesystem::remove(tmp, ec);
        return false;
    }
    std::filesystem::rename(tmp, to, ec);
    if (ec) {
        std::filesystem::remove(tmp, ec);
        return false;
    }
    std::error_code rm_ec;
    std::filesystem::remove(from, rm_ec);
    if (rm_ec) {
        web::log::warn("upload: failed to remove staging file {}: {}", from.string(), rm_ec.message());
    }
    return true;
}

// Creates an empty file at `wanted`, or at name_1.ext and so on when it is taken, and returns its path. Creating it
// is what claims the name: with a check followed by a move, two uploads could both see it free and one would be lost.
inline auto claim_name(const std::filesystem::path& wanted) -> std::optional<std::filesystem::path> {
    const auto stem = wanted.stem().string();
    const auto ext = wanted.extension().string();
    constexpr int k_numbered = 100; // then random, so a popular name does not cost a check per earlier upload
    auto path = wanted;
    for (int i = 1; i <= k_numbered + 10; ++i) {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg,*-signed-bitwise): POSIX open
        const int fd = ::open(path.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
        if (fd >= 0) {
            ::close(fd);
            return path;
        }
        if (errno != EEXIST) {
            return std::nullopt;
        }
        const auto suffix = i < k_numbered ? std::to_string(i) : web::crypto::random_hex(8);
        path = wanted.parent_path() / std::format("{}_{}{}", stem, suffix, ext);
    }
    return std::nullopt;
}

// Returns false if dir is invalid: doesn't exist, not a directory,
// world-readable, or resolves outside project_root.
inline auto validate_dir(const std::filesystem::path& dir, const std::filesystem::path& project_root) -> bool {
    std::error_code ec;
    const auto canon = std::filesystem::canonical(dir, ec);
    if (ec) {
        return false;
    }
    if (!std::filesystem::is_directory(canon, ec) || ec) {
        return false;
    }

    // Not world-readable
    const auto perms = std::filesystem::status(canon, ec).permissions();
    if (ec) {
        return false;
    }
    if ((perms & std::filesystem::perms::others_read) != std::filesystem::perms::none) {
        return false;
    }

    // Jailed to project_root
    const auto root = std::filesystem::canonical(project_root, ec);
    if (ec) {
        return false;
    }
    auto root_s = root.string();
    if (root_s.back() != '/') {
        root_s += '/';
    }
    const auto canon_s = canon.string();
    return canon_s == root_s.substr(0, root_s.size() - 1) || canon_s.starts_with(root_s);
}

} // namespace detail

// ── Built-in validators ──────────────────────────────────────────────────────

// Detects type from magic bytes, sets detected_type, passes if it matches allowed.
inline auto magic_bytes(std::vector<web::FileType> allowed) -> FileValidator {
    return [allowed = std::move(allowed)](web::UploadedFile& f) -> bool {
        f.detected_type = web::detail::detect_type(f.path);
        return std::ranges::contains(allowed, f.detected_type);
    };
}

// Passes if file size ≤ bytes.
inline auto max_size(std::uintmax_t bytes) -> FileValidator {
    return [bytes](web::UploadedFile& f) -> bool {
        std::error_code ec;
        return std::filesystem::file_size(f.path, ec) <= bytes && !ec;
    };
}

// ── Middleware factory ───────────────────────────────────────────────────────

struct AllowConfig {
    std::filesystem::path validated_dir;   // destination after guard pass; required
    std::filesystem::path project_root;    // jail boundary; defaults to current_path()
    std::vector<web::FileType> types;      // allowed types; empty = any
    std::vector<FileValidator> validators; // extra validators run after magic check
    bool check_magic = true;
};

// Route guard. On pass: moves each file tmp → validated_dir, updates path.
// On fail: removes all files from tmp, returns 422.
// Returns 500 if validated_dir fails directory validation.
inline auto allow(AllowConfig cfg) -> web::Middleware {
    return [cfg = std::move(cfg)](const web::Request& req, const web::Next& next) -> web::Response {
        auto& files = web::Context::current().files;
        if (files.empty()) {
            return next();
        }

        std::error_code cwd_ec;
        const auto root = cfg.project_root.empty() ? std::filesystem::current_path(cwd_ec) : cfg.project_root;
        if (cwd_ec || !detail::validate_dir(cfg.validated_dir, root)) {
            detail::remove_all_files(files);
            files.clear();
            req.files.clear();
            return {.status = web::status::internal_error};
        }

        for (auto& file : files) {
            if (file.validated_dir.empty()) {
                file.validated_dir = cfg.validated_dir;
            }

            if (cfg.check_magic) {
                file.detected_type = web::detail::detect_type(file.path);
                if (!cfg.types.empty() && !std::ranges::contains(cfg.types, file.detected_type)) {
                    detail::remove_all_files(files);
                    files.clear();
                    req.files.clear();
                    return {.status = web::status::unprocessable_entity};
                }
            }

            if (!std::ranges::all_of(cfg.validators, [&](const auto& v) -> bool { return v(file); })) {
                detail::remove_all_files(files);
                files.clear();
                req.files.clear();
                return {.status = web::status::unprocessable_entity};
            }

            auto dest = file.validated_dir / file.path.filename();
            const auto claimed = detail::claim_name(dest);
            if (!claimed || !detail::atomic_move(file.path, *claimed)) {
                if (claimed) {
                    std::error_code ec;
                    std::filesystem::remove(*claimed, ec);
                }
                detail::remove_all_files(files);
                files.clear();
                req.files.clear();
                return {.status = web::status::internal_error};
            }
            dest = *claimed;
            file.filename = dest.filename().string();
            file.path = std::move(dest);
        }

        req.files = files;
        return next();
    };
}

} // namespace uploads
