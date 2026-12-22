#pragma once
#ifdef REVET_DB_SQLITE

#include <algorithm>
#include <condition_variable>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <functional>
#include <list>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

#include "../multi_user.hpp"
#include "sqlite.hpp"

namespace db::sqlite {

struct UserPoolOptions {
    std::string base_path; // supports "env:VAR"
    int pool_size = 2;
    std::size_t max_open_pools = 32;
};

// Bounded LRU cache of per-user SQLite pools.
// Every user gets <base_dir>/users/<user>/<filename> inside 0700 directories.
class UserPools {
public:
    explicit UserPools(const UserPoolOptions& opts)
        : base_path_(resolve_base_path(opts.base_path)), filename_(base_path_.filename()),
          users_root_((base_path_.parent_path().empty() ? std::filesystem::path(".") : base_path_.parent_path()) /
                      "users"),
          pool_size_(opts.pool_size), max_open_pools_(opts.max_open_pools) {
        if (pool_size_ <= 0) {
            throw std::invalid_argument("db::sqlite::UserPools: pool_size must be positive");
        }
        if (max_open_pools_ == 0) {
            throw std::invalid_argument("db::sqlite::UserPools: max_open_pools must be positive");
        }
    }

    explicit UserPools(std::string_view base_path, int pool_size = 2, std::size_t max_open_pools = 32)
        : UserPools(UserPoolOptions{
              .base_path = std::string(base_path),
              .pool_size = pool_size,
              .max_open_pools = max_open_pools,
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
        return users_root_ / std::string(user) / filename_;
    }

    [[nodiscard]] auto pool_for(std::string_view user) -> std::shared_ptr<Pool> {
        validate_user(user);
        const std::string key(user);
        std::shared_ptr<Pending> inflight;
        bool is_creator = false;
        std::function<void(Handle<Write>&)> init;
        std::filesystem::path db_path;
        std::uint64_t gen = 0;

        {
            const std::scoped_lock lock(mu_);
            if (const auto it = index_.find(key); it != index_.end()) {
                lru_.splice(lru_.begin(), lru_, it->second);
                return it->second->second;
            }
            if (const auto pit = pending_.find(key); pit != pending_.end()) {
                inflight = pit->second;
            } else {
                // Prepare throwing operations BEFORE inserting into pending_ so an exception
                // can never leave a permanently wedged pending_ entry.
                init = init_hook_;
                db_path = users_root_ / key / filename_;
                gen = generation_;
                inflight = std::make_shared<Pending>();
                pending_.emplace(key, inflight);
                is_creator = true;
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
            web::user::detail::ensure_private_dir(users_root_);
            web::user::detail::ensure_private_dir(db_path.parent_path());

            auto pool = std::make_shared<Pool>(db_path.string(), pool_size_);
            if (init) {
                Handle<Write> handle(pool);
                init(handle);
            }

            {
                const std::scoped_lock lock(mu_);
                if (gen == generation_) {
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

    [[nodiscard]] auto base_path() const noexcept -> const std::filesystem::path& {
        return base_path_;
    }

    void evict(std::string_view user) {
        LruList evicted;
        {
            const std::scoped_lock lock(mu_);
            ++generation_;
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
            ++generation_;
            evicted.swap(lru_);
            index_.clear();
        }
    }

    [[nodiscard]] auto list_users() const -> std::vector<std::string> {
        namespace fs = std::filesystem;
        std::vector<std::string> users;
        std::error_code ec;
        auto it = fs::directory_iterator(users_root_, ec);
        if (ec) {
            return users;
        }
        for (const auto end = fs::directory_iterator{}; it != end; it.increment(ec)) {
            if (ec) {
                ec.clear();
                continue;
            }
            const auto st = fs::symlink_status(it->path(), ec);
            if (ec || st.type() != fs::file_type::directory) {
                ec.clear();
                continue;
            }
            std::string name = it->path().filename().string();
            if (!web::user::is_valid_id(name)) {
                continue;
            }
            const auto db_st = fs::symlink_status(it->path() / filename_, ec);
            if (!ec && db_st.type() == fs::file_type::regular) {
                users.push_back(std::move(name));
            }
        }
        std::ranges::sort(users);
        return users;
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

    mutable std::mutex mu_;
    std::uint64_t generation_ = 0;
    LruList lru_;
    std::unordered_map<std::string, LruList::iterator> index_;
    std::unordered_map<std::string, std::shared_ptr<Pending>> pending_;
    std::function<void(Handle<Write>&)> init_hook_;
};

} // namespace db::sqlite

#endif // REVET_DB_SQLITE
