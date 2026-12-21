#pragma once
#ifdef REVET_DB_SQLITE

#include <algorithm>
#include <array>
#include <cerrno>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <exception>
#include <fcntl.h>
#include <filesystem>
#include <functional>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <system_error>
#include <unistd.h>
#include <unordered_map>
#include <utility>
#include <vector>
#ifdef __APPLE__
#include <sys/attr.h>
#include <sys/vnode.h>
#endif

#include "../c_api.hpp"
#include "../multi_user.hpp"
#include "sqlite.hpp"

namespace db::sqlite {

struct UserPoolOptions {
    std::string base_path; // supports "env:VAR"
    int pool_size = 2;
    std::size_t max_open_pools = 32;
    std::string owner; // optional owner username or "env:VAR"
};

// Bounded LRU cache of per-user SQLite pools.
// The configured owner keeps the legacy base_path; every other user gets
// <base_dir>/users/<user>/<filename> inside 0700 directories.
class UserPools {
public:
    explicit UserPools(const UserPoolOptions& opts)
        : base_path_(resolve_base_path(opts.base_path)), filename_(base_path_.filename()),
          users_root_((base_path_.parent_path().empty() ? std::filesystem::path(".") : base_path_.parent_path()) /
                      "users"),
          pool_size_(opts.pool_size), max_open_pools_(opts.max_open_pools),
          owner_(web::user::resolve_owner(opts.owner)) {
        if (pool_size_ <= 0) {
            throw std::invalid_argument("db::sqlite::UserPools: pool_size must be positive");
        }
        if (max_open_pools_ == 0) {
            throw std::invalid_argument("db::sqlite::UserPools: max_open_pools must be positive");
        }
    }

    explicit UserPools(std::string_view base_path, int pool_size = 2, std::size_t max_open_pools = 32,
                       std::string_view owner = {})
        : UserPools(UserPoolOptions{
              .base_path = std::string(base_path),
              .pool_size = pool_size,
              .max_open_pools = max_open_pools,
              .owner = std::string(owner),
          }) {}

    ~UserPools() = default;
    UserPools(const UserPools&) = delete;
    auto operator=(const UserPools&) -> UserPools& = delete;
    UserPools(UserPools&&) = delete;
    auto operator=(UserPools&&) -> UserPools& = delete;

    // Registers a schema/migration hook invoked once whenever a user's pool is opened.
    void set_init(std::function<void(Handle<Write>&)> fn) {
        const std::scoped_lock lock(mu_);
        init_hook_ = std::move(fn);
    }

    [[nodiscard]] auto path_for(std::string_view user) const -> std::filesystem::path {
        validate_user(user);
        if (!owner_.empty() && user == owner_) {
            return base_path_;
        }
        return users_root_ / std::string(user) / filename_;
    }

    [[nodiscard]] auto pool_for(std::string_view user) -> std::shared_ptr<Pool> {
        validate_user(user);
        const std::string key(user);
        std::shared_ptr<Pending> inflight;
        bool is_creator = false;
        std::function<void(Handle<Write>&)> init;
        bool is_owner = false;
        std::filesystem::path db_path;

        {
            const std::scoped_lock lock(mu_);
            if (const auto it = index_.find(key); it != index_.end()) {
                lru_.splice(lru_.begin(), lru_, it->second);
                return it->second->second;
            }
            if (const auto pit = pending_.find(key); pit != pending_.end()) {
                inflight = pit->second;
            } else {
                inflight = std::make_shared<Pending>();
                pending_.emplace(key, inflight);
                is_creator = true;
                init = init_hook_;
                is_owner = !owner_.empty() && key == owner_;
                db_path = is_owner ? base_path_ : (users_root_ / key / filename_);
            }
        }

        if (!is_creator) {
            std::unique_lock plock(inflight->mu);
            inflight->cv.wait(plock, [&] -> bool { return inflight->done; });
            if (inflight->error) {
                std::rethrow_exception(inflight->error);
            }
            return inflight->pool;
        }

        LruList evicted;
        try {
            if (is_owner) {
                if (const auto parent = db_path.parent_path(); !parent.empty()) {
                    std::error_code ec;
                    std::filesystem::create_directories(parent, ec);
                    if (ec) {
                        throw std::filesystem::filesystem_error("db::sqlite::UserPools: cannot create parent directory",
                                                                parent, ec);
                    }
                }
            } else {
                web::user::detail::ensure_private_dir(users_root_);
                web::user::detail::ensure_private_dir(db_path.parent_path());
            }

            auto pool = std::make_shared<Pool>(db_path.string(), pool_size_);
            if (init) {
                Handle<Write> handle(pool);
                init(handle);
            }

            {
                const std::scoped_lock lock(mu_);
                if (const auto existing = index_.find(key); existing != index_.end()) {
                    lru_.splice(lru_.begin(), lru_, existing->second);
                    pool = existing->second->second;
                } else {
                    auto node_it = lru_.emplace(lru_.begin(), key, pool);
                    try {
                        index_.emplace(key, node_it);
                    } catch (...) {
                        lru_.erase(node_it);
                        throw;
                    }
                    while (lru_.size() > max_open_pools_) {
                        const auto victim = std::prev(lru_.end());
                        index_.erase(victim->first);
                        evicted.splice(evicted.end(), lru_, victim);
                    }
                }
                pending_.erase(key);
            }

            {
                const std::scoped_lock plock(inflight->mu);
                inflight->pool = pool;
                inflight->done = true;
            }
            inflight->cv.notify_all();
            return pool;
        } catch (...) {
            const std::exception_ptr ex = std::current_exception();
            {
                const std::scoped_lock lock(mu_);
                pending_.erase(key);
            }
            {
                const std::scoped_lock plock(inflight->mu);
                inflight->error = ex;
                inflight->done = true;
            }
            inflight->cv.notify_all();
            std::rethrow_exception(ex);
        }
    }

    template<typename Intent = Read>
    [[nodiscard]] auto handle_for(std::string_view user) -> Handle<Intent> {
        return Handle<Intent>(pool_for(user));
    }

    template<typename Intent = Read>
    [[nodiscard]] auto current() -> Handle<Intent> {
        return handle_for<Intent>(web::user::current());
    }

    [[nodiscard]] auto open_pool_count() const -> std::size_t {
        const std::scoped_lock lock(mu_);
        return index_.size();
    }

    [[nodiscard]] auto max_open_pools() const noexcept -> std::size_t {
        return max_open_pools_;
    }

    [[nodiscard]] auto owner() const noexcept -> std::string_view {
        return owner_;
    }

    [[nodiscard]] auto base_path() const noexcept -> const std::filesystem::path& {
        return base_path_;
    }

    void evict(std::string_view user) {
        LruList evicted;
        {
            const std::scoped_lock lock(mu_);
            const auto it = index_.find(std::string(user));
            if (it == index_.end()) {
                return;
            }
            evicted.splice(evicted.end(), lru_, it->second);
            index_.erase(it);
        }
    }

    void evict_all() {
        LruList evicted;
        {
            const std::scoped_lock lock(mu_);
            evicted.swap(lru_);
            index_.clear();
        }
    }

    [[nodiscard]] auto list_users() const -> std::vector<std::string> {
        std::vector<std::string> users;
        struct stat st{};
        if (!owner_.empty() && ::stat(base_path_.c_str(), &st) == 0 && S_ISREG(st.st_mode)) {
            users.push_back(owner_);
        }
        // NOLINTBEGIN(cppcoreguidelines-pro-type-vararg,cppcoreguidelines-pro-bounds-pointer-arithmetic,cppcoreguidelines-pro-bounds-constant-array-index,cppcoreguidelines-pro-bounds-avoid-unchecked-container-access,modernize-use-integer-sign-comparison)
        const web::c_api::UniqueFd dir_fd(::open(users_root_.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
        if (!dir_fd) {
            return users;
        }
        const std::string& fname = filename_.native();
        const auto check_user = [&](std::string_view name) -> void {
            if (!web::user::is_valid_id(name)) {
                return;
            }
            if (!owner_.empty() && name == owner_) {
                return;
            }
            const std::size_t need = name.size() + 1 + fname.size();
            if (need < 320) {
                std::array<char, 320> rel{};
                std::memcpy(rel.data(), name.data(), name.size());
                rel[name.size()] = '/';
                std::memcpy(rel.data() + name.size() + 1, fname.data(), fname.size());
                struct stat ust{};
                if (::fstatat(dir_fd.get(), rel.data(), &ust, 0) == 0 && S_ISREG(ust.st_mode)) {
                    users.emplace_back(name);
                }
            } else {
                std::string rel;
                rel.reserve(need);
                rel.append(name);
                rel.push_back('/');
                rel.append(fname);
                struct stat ust{};
                if (::fstatat(dir_fd.get(), rel.c_str(), &ust, 0) == 0 && S_ISREG(ust.st_mode)) {
                    users.emplace_back(name);
                }
            }
        };

#ifdef __APPLE__
        struct attrlist alist{};
        alist.bitmapcount = ATTR_BIT_MAP_COUNT;
        alist.commonattr = ATTR_CMN_RETURNED_ATTRS | ATTR_CMN_NAME | ATTR_CMN_OBJTYPE;
        alignas(8) std::array<char, 16384> buf{};
        for (;;) {
            const int count = ::getattrlistbulk(dir_fd.get(), &alist, buf.data(), buf.size(), 0);
            if (count <= 0) {
                break;
            }
            const char* p = buf.data();
            const char* const buf_end = buf.data() + buf.size();
            for (int i = 0; i < count; ++i) {
                if (static_cast<std::size_t>(buf_end - p) < sizeof(std::uint32_t) + sizeof(attribute_set_t)) {
                    break;
                }
                std::uint32_t entry_len = 0;
                std::memcpy(&entry_len, p, sizeof(entry_len));
                if (entry_len < sizeof(entry_len) + sizeof(attribute_set_t) ||
                    static_cast<std::size_t>(buf_end - p) < entry_len) {
                    break;
                }
                const char* const entry_end = p + entry_len;
                const char* cur = p + sizeof(entry_len);
                attribute_set_t returned{};
                std::memcpy(&returned, cur, sizeof(returned));
                cur += sizeof(returned);
                std::string_view name;
                if ((returned.commonattr & ATTR_CMN_NAME) != 0U &&
                    static_cast<std::size_t>(entry_end - cur) >= sizeof(attrreference_t)) {
                    attrreference_t ref{};
                    std::memcpy(&ref, cur, sizeof(ref));
                    if (ref.attr_dataoffset >= 0 &&
                        static_cast<std::size_t>(entry_end - cur) >= static_cast<std::size_t>(ref.attr_dataoffset)) {
                        const char* nptr = cur + ref.attr_dataoffset;
                        const std::size_t nlen =
                            ref.attr_length > 0 ? static_cast<std::size_t>(ref.attr_length - 1) : 0U;
                        if (static_cast<std::size_t>(entry_end - nptr) >= nlen) {
                            name = std::string_view(nptr, nlen);
                        }
                    }
                    cur += sizeof(ref);
                }
                fsobj_type_t obj_type = VNON;
                if ((returned.commonattr & ATTR_CMN_OBJTYPE) != 0U &&
                    static_cast<std::size_t>(entry_end - cur) >= sizeof(fsobj_type_t)) {
                    std::memcpy(&obj_type, cur, sizeof(obj_type));
                }
                if (obj_type == VDIR && !name.empty()) {
                    check_user(name);
                }
                p = entry_end;
            }
        }
#else
        const int dup_fd = ::dup(dir_fd.get());
        if (dup_fd >= 0) {
            struct DirCloser {
                void operator()(DIR* d) const noexcept {
                    if (d != nullptr) {
                        ::closedir(d);
                    }
                }
            };
            const std::unique_ptr<DIR, DirCloser> dir(::fdopendir(dup_fd));
            if (!dir) {
                ::close(dup_fd);
            } else {
                while (const dirent* ent = ::readdir(dir.get())) {
                    if (ent->d_type == DT_DIR || ent->d_type == DT_UNKNOWN) {
                        check_user(ent->d_name);
                    }
                }
            }
        }
#endif
        // NOLINTEND(cppcoreguidelines-pro-type-vararg,cppcoreguidelines-pro-bounds-pointer-arithmetic,cppcoreguidelines-pro-bounds-constant-array-index,cppcoreguidelines-pro-bounds-avoid-unchecked-container-access,modernize-use-integer-sign-comparison)
        std::ranges::sort(users);
        users.erase(std::ranges::unique(users).begin(), users.end());
        return users;
    }

    auto backup_user(std::string_view user, const BackupOptions& opts) -> std::optional<std::filesystem::path> {
        auto handle = handle_for<Read>(user);
        return db::sqlite::backup(handle, opts);
    }

private:
    struct Pending {
        std::mutex mu;
        std::condition_variable cv;
        bool done = false;
        std::shared_ptr<Pool> pool;
        std::exception_ptr error;
    };

    using LruList = std::list<std::pair<std::string, std::shared_ptr<Pool>>>;

    static void validate_user(std::string_view user) {
        if (!web::user::is_valid_id(user)) {
            throw std::invalid_argument("db::sqlite::UserPools: invalid user id");
        }
    }

    static auto resolve_base_path(std::string_view raw) -> std::filesystem::path {
        if (raw.empty()) {
            throw std::invalid_argument("db::sqlite::UserPools: base_path must not be empty");
        }
        std::string resolved(raw);
        if (resolved.starts_with("env:")) {
            const std::string var = resolved.substr(4);
            if (var.empty()) {
                throw std::invalid_argument("db::sqlite::UserPools: env variable name must not be empty");
            }
            const char* value = std::getenv(var.c_str());
            if (value == nullptr || *value == '\0') {
                throw std::runtime_error("db::sqlite::UserPools: " + var + " is not set");
            }
            resolved = value;
        }
        std::filesystem::path p(resolved);
        const auto name = p.filename();
        if (name.empty() || name == "." || name == "..") {
            throw std::invalid_argument("db::sqlite::UserPools: base_path must include a filename");
        }
        return p;
    }

    std::filesystem::path base_path_;
    std::filesystem::path filename_;
    std::filesystem::path users_root_;
    int pool_size_;
    std::size_t max_open_pools_;
    std::string owner_;

    mutable std::mutex mu_;
    LruList lru_;
    std::unordered_map<std::string, LruList::iterator> index_;
    std::unordered_map<std::string, std::shared_ptr<Pending>> pending_;
    std::function<void(Handle<Write>&)> init_hook_;
};

} // namespace db::sqlite

#endif // REVET_DB_SQLITE
