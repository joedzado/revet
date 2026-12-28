#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <revet/web.hpp>
#include <vector>

namespace uploads {

using FileValidator = std::function<bool(web::UploadedFile&)>;

namespace detail {
void remove_all_files(const std::vector<web::UploadedFile>& files);
auto atomic_move(const std::filesystem::path& from, const std::filesystem::path& to) -> bool;
auto claim_name(const std::filesystem::path& wanted) -> std::optional<std::filesystem::path>;
auto validate_dir(const std::filesystem::path& dir, const std::filesystem::path& project_root) -> bool;
} // namespace detail

// ── Built-in validators ──────────────────────────────────────────────────────
auto magic_bytes(std::vector<web::FileType> allowed) -> FileValidator;
auto max_size(std::uintmax_t bytes) -> FileValidator;

// ── Middleware factory ───────────────────────────────────────────────────────
struct AllowConfig {
    std::filesystem::path validated_dir;   // destination after guard pass; required
    std::filesystem::path project_root;    // jail boundary; defaults to current_path()
    std::vector<web::FileType> types;      // allowed types; empty = any
    std::vector<FileValidator> validators; // extra validators run after magic check
    bool check_magic = true;
};

auto allow(AllowConfig cfg) -> web::Middleware;

} // namespace uploads
