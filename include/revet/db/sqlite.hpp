#ifndef REVET_DB_SQLITE_HPP
#define REVET_DB_SQLITE_HPP

#pragma once
#ifdef REVET_DB_SQLITE
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <format>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <ranges>
#include <revet/task.hpp>
#include <semaphore>
#include <span>
#include <sqlite3.h>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <unistd.h>
#include <vector>

#include "../c_api.hpp"
#include "common.hpp"

namespace db::sqlite {

using Row = std::vector<std::string>;
using Result = std::vector<Row>;
using NullableRow = std::vector<std::optional<std::string>>;
using NullableResult = std::vector<NullableRow>;

// The library this binary links behind db::sqlite: "sqlite", "libsql" or "turso".
// Chosen at build time (`engine` on the resource in revet.toml, or -DREVET_SQLITE_ENGINE).
[[nodiscard]] constexpr auto engine() noexcept -> std::string_view {
#ifdef REVET_SQLITE_ENGINE
    return REVET_SQLITE_ENGINE;
#else
    return "sqlite";
#endif
}
// The linked library's own version string.
[[nodiscard]] inline auto engine_version() -> std::string {
    const char* v = sqlite3_libversion();
    return v != nullptr ? v : "";
}

inline void check_bind(sqlite3_stmt* stmt, int rc) {
    // SQLITE_RANGE is allowed so existing callers that pass a dummy arg to a 0-placeholder query keep working.
    if (rc != SQLITE_OK && rc != SQLITE_RANGE) {
        const char* msg = sqlite3_errmsg(sqlite3_db_handle(stmt));
        throw std::runtime_error(std::format("db::sqlite: bind failed ({}): {}", rc, msg != nullptr ? msg : "unknown"));
    }
}

template<typename T>
inline void bind_arg(sqlite3_stmt* stmt, int idx, T&& arg) {
    using U = std::remove_cvref_t<T>;
    if constexpr (std::is_same_v<U, std::nullopt_t>) {
        check_bind(stmt, sqlite3_bind_null(stmt, idx));
    } else if constexpr (requires {
                             arg.has_value();
                             *arg;
                         }) {
        if (arg) {
            bind_arg(stmt, idx, *arg);
        } else {
            check_bind(stmt, sqlite3_bind_null(stmt, idx));
        }
    } else if constexpr (std::is_same_v<U, bool>) {
        check_bind(stmt, sqlite3_bind_int(stmt, idx, arg ? 1 : 0));
    } else if constexpr (std::is_floating_point_v<U>) {
        check_bind(stmt, sqlite3_bind_double(stmt, idx, static_cast<double>(arg)));
    } else if constexpr (std::is_integral_v<U> && !std::is_same_v<U, bool>) {
        if constexpr (std::is_unsigned_v<U>) {
            if constexpr (sizeof(U) >= 8) {
                if (arg > static_cast<U>(std::numeric_limits<sqlite3_int64>::max())) {
                    throw std::overflow_error("db::sqlite: unsigned integer exceeds int64 max");
                }
            }
            check_bind(stmt, sqlite3_bind_int64(stmt, idx, static_cast<sqlite3_int64>(arg)));
        } else if constexpr (sizeof(U) <= 4) {
            check_bind(stmt, sqlite3_bind_int(stmt, idx, static_cast<int>(arg)));
        } else {
            check_bind(stmt, sqlite3_bind_int64(stmt, idx, static_cast<sqlite3_int64>(arg)));
        }
    } else if constexpr (requires { arg.to_string(); } && !std::is_convertible_v<U, std::string_view>) {
        const std::string s = arg.to_string(); // revet::Decimal and similar
        if (s.size() > static_cast<size_t>(std::numeric_limits<int>::max())) {
            throw std::length_error("db::sqlite: text parameter too large");
        }
        check_bind(stmt, sqlite3_bind_text(stmt, idx, web::c_api::non_null_cstr(s), static_cast<int>(s.size()),
                                           SQLITE_TRANSIENT));
    } else {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-array-to-pointer-decay,hicpp-no-array-decay)
        const std::string s{std::forward<T>(arg)};
        if (s.size() > static_cast<size_t>(std::numeric_limits<int>::max())) {
            throw std::length_error("db::sqlite: text parameter too large");
        }
        check_bind(stmt, sqlite3_bind_text(stmt, idx, web::c_api::non_null_cstr(s), static_cast<int>(s.size()),
                                           SQLITE_TRANSIENT));
    }
}

// Runs on every connection a pool opens, for custom functions and collations. Register
// before the first pool opens. sqlite3_auto_extension can't do this: Apple's SQLite
// ignores it.
inline auto connection_hooks() -> std::vector<std::function<void(sqlite3*)>>& {
    static std::vector<std::function<void(sqlite3*)>> hooks;
    return hooks;
}
inline void on_open(std::function<void(sqlite3*)> hook) {
    connection_hooks().push_back(std::move(hook));
}

class Pool {
public:
    Pool(Pool&&) = delete;
    auto operator=(Pool&&) -> Pool& = delete;
    Pool(std::string_view path, int size) {
        if (size <= 0) {
            throw std::invalid_argument("db::sqlite: pool size must be positive");
        }
        conns_.reserve(static_cast<size_t>(size));
        std::string path_str(path); // Convert to null-terminated string
        if (path_str.starts_with("env:")) {
            const char* value = std::getenv(path_str.substr(4).c_str());
            if (value == nullptr || *value == '\0') {
                throw std::runtime_error("db::sqlite: " + path_str.substr(4) + " is not set");
            }
            path_str = value;
        }
        try {
            for (int i = 0; i < size; ++i) {
                sqlite3* c = nullptr;
                const int rc =
                    sqlite3_open_v2(path_str.c_str(), &c, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr);
                if (rc != SQLITE_OK) {
                    const char* errmsg = c != nullptr ? sqlite3_errmsg(c) : "unknown";
                    const std::string full_error =
                        std::format("db::sqlite: cannot open {} (errno={}, msg={})", path_str, rc, errmsg);
                    if (c != nullptr) {
                        sqlite3_close(c);
                    }
                    throw std::runtime_error(full_error);
                }
                conns_.push_back(c);
                // Readers keep working during a write, a busy database waits rather than
                // failing at once, and foreign keys are off unless asked for.
                sqlite3_busy_timeout(c, 5000);
                char* pragma_err = nullptr;
                const int prc =
                    sqlite3_exec(c, "PRAGMA journal_mode=WAL; PRAGMA synchronous=NORMAL; PRAGMA foreign_keys=ON;",
                                 nullptr, nullptr, &pragma_err);
                if (prc != SQLITE_OK) {
                    const std::string msg = pragma_err != nullptr ? pragma_err : sqlite3_errmsg(c);
                    if (pragma_err != nullptr) {
                        sqlite3_free(pragma_err);
                    }
                    throw std::runtime_error("db::sqlite: pragma failed: " + msg);
                }
                for (const auto& hook : connection_hooks()) {
                    hook(c);
                }
            }
        } catch (...) {
            std::ranges::for_each(conns_, sqlite3_close);
            conns_.clear();
            throw;
        }
    }
    ~Pool() {
        std::ranges::for_each(conns_, sqlite3_close);
    }
    Pool(const Pool&) = delete;
    auto operator=(const Pool&) -> Pool& = delete;

    // Thread-reentrant acquire: if the current thread already holds a connection from this
    // pool, reuse it instead of blocking on a second slot (prevents pool self-deadlocks when
    // helper functions acquire a handle while the caller still holds one).
    auto acquire() -> sqlite3* {
        auto& leases = thread_leases();
        for (auto& lease : leases) {
            if (lease.pool == this) {
                ++lease.depth;
                return lease.conn;
            }
        }
        std::unique_lock lock(mu_);
        cv_.wait(lock, [&] -> bool { return !conns_.empty(); });
        auto* const c = conns_.back();
        conns_.pop_back();
        leases.push_back({this, c, 1});
        return c;
    }
    void release(sqlite3* c) {
        auto& leases = thread_leases();
        for (size_t i = 0; i < leases.size(); ++i) {
            if (leases[i].pool == this && leases[i].conn == c) {
                if (--leases[i].depth > 0) {
                    return;
                }
                leases[i] = leases.back();
                leases.pop_back();
                break;
            }
        }
        if (sqlite3_get_autocommit(c) == 0) {
            (void)sqlite3_exec(c, "ROLLBACK", nullptr, nullptr, nullptr);
        }
        {
            const std::scoped_lock lock(mu_);
            conns_.push_back(c);
        }
        cv_.notify_one();
    }
    void acquire_write() {
        write_sem_.acquire();
    }
    void release_write() noexcept {
        write_sem_.release();
    }

private:
    struct ThreadLease {
        const Pool* pool = nullptr;
        sqlite3* conn = nullptr;
        int depth = 0;
    };
    static auto thread_leases() -> std::vector<ThreadLease>& {
        thread_local std::vector<ThreadLease> leases;
        return leases;
    }

    std::vector<sqlite3*> conns_;
    std::mutex mu_;
    std::condition_variable cv_;
    std::binary_semaphore write_sem_{1};
};

// ── Handle<Intent> ────────────────────────────────────────────────────────────

template<typename Intent = Read>
class Handle {
public:
    Handle(Handle&&) = delete;
    auto operator=(Handle&&) -> Handle& = delete;
    explicit Handle(Pool& pool) : pool_(pool) {
        if constexpr (std::is_same_v<Intent, Write>) {
            write_lock_.emplace(pool_);
        }
        conn_ = pool_.acquire();
    }
    // NOLINTNEXTLINE(bugprone-exception-escape): release() only push_backs into capacity reserved for every connection
    ~Handle() {
        if (conn_ != nullptr) {
            pool_.release(conn_);
        }
    }
    Handle(const Handle&) = delete;
    auto operator=(const Handle&) -> Handle& = delete;

    // Read — always available
    auto query(std::string_view sql) -> Result {
        return const_cast<const Handle*>(this)->query(sql);
    }
    [[nodiscard]] auto query(std::string_view sql) const -> Result {
        struct ExecState {
            Result result;
            std::exception_ptr ex;
        };
        ExecState state;
        char* err = nullptr;
        // string_view does not guarantee a terminating NUL.
        const std::string text(sql);
        const int rc = sqlite3_exec(
            conn_, text.c_str(),
            [](void* data, int cols, char** vals, char**) -> int {
                auto& st = *static_cast<ExecState*>(data);
                try {
                    st.result.push_back(
                        std::span(vals, static_cast<size_t>(cols)) |
                        std::views::transform([](const char* v) -> std::string { return v != nullptr ? v : ""; }) |
                        std::ranges::to<Row>());
                    return 0;
                } catch (...) {
                    st.ex = std::current_exception();
                    return 1;
                }
            },
            &state, &err);
        if (state.ex) {
            if (err != nullptr) {
                sqlite3_free(err);
            }
            std::rethrow_exception(state.ex);
        }
        if (rc != SQLITE_OK || err != nullptr) {
            const std::string msg = err != nullptr ? std::string(err) : std::string(sqlite3_errmsg(conn_));
            if (err != nullptr) {
                sqlite3_free(err);
            }
            throw std::runtime_error(msg);
        }
        return state.result;
    }

    template<typename... Args>
    auto query(std::string_view sql, Args&&... args) -> Result {
        return const_cast<const Handle*>(this)->query(sql, std::forward<Args>(args)...);
    }
    template<typename... Args>
    [[nodiscard]] auto query(std::string_view sql, Args&&... args) const -> Result {
        return run<Row>(sql, std::forward<Args>(args)...);
    }

    // As query, but a NULL column is std::nullopt rather than an empty string.
    template<typename... Args>
    [[nodiscard]] auto query_nullable(std::string_view sql, Args&&... args) const -> NullableResult {
        return run<NullableRow>(sql, std::forward<Args>(args)...);
    }

    // Typed results. NULL needs std::optional<T>; a bad value throws.
    //   for (auto [id, total] : h.query_as<std::string, double>("select id, sum(x) from t group by id")) ...
    //   auto n = h.scalar<int64_t>("select count(*) from t").value_or(0);
    template<typename... Cols, typename... Args>
    auto query_as(std::string_view sql, Args&&... args) -> std::vector<std::tuple<Cols...>> {
        return db::typed<Cols...>(query_nullable(sql, std::forward<Args>(args)...));
    }
    // First column of the first row; nullopt if there are no rows or it is NULL.
    template<typename T, typename... Args>
    auto scalar(std::string_view sql, Args&&... args) -> std::optional<T> {
        auto raw = query_nullable(sql, std::forward<Args>(args)...);
        if (raw.empty() || raw.at(0).empty() || !raw.at(0).at(0)) {
            return std::nullopt;
        }
        return db::detail::convert<T>(raw.at(0).at(0), 0);
    }

    // Write — only available on Handle<Write>
    template<typename... Args>
    void exec(std::string_view sql, Args&&... args)
        requires std::is_same_v<Intent, Write>
    {
        query(sql, std::forward<Args>(args)...);
    }

    // Runs a statement without parameters and reports failure instead of throwing; for cleanup paths.
    auto try_exec(const char* sql) noexcept -> bool
        requires std::is_same_v<Intent, Write>
    {
        return sqlite3_exec(conn_, sql, nullptr, nullptr, nullptr) == SQLITE_OK;
    }

    // Async variants — run on the I/O pool, free the calling coroutine
    // NOLINTBEGIN(cppcoreguidelines-missing-std-forward): args are forwarded into the captured tuple
    template<typename... Args>
    auto async_query(std::string_view sql, Args&&... args) const {
        return web::run_on_io(
            [this, s = std::string(sql), t = std::tuple<std::decay_t<Args>...>(std::forward<Args>(args)...)] -> auto {
                return std::apply([&](const auto&... a) -> auto { return query(s, a...); }, t);
            });
    }

    template<typename... Args>
    auto async_query_nullable(std::string_view sql, Args&&... args) const {
        return web::run_on_io(
            [this, s = std::string(sql), t = std::tuple<std::decay_t<Args>...>(std::forward<Args>(args)...)] -> auto {
                return std::apply([&](const auto&... a) -> auto { return query_nullable(s, a...); }, t);
            });
    }

    template<typename... Args>
    auto async_exec(std::string_view sql, Args&&... args)
        requires std::is_same_v<Intent, Write>
    {
        return web::run_on_io(
            [this, s = std::string(sql), t = std::tuple<std::decay_t<Args>...>(std::forward<Args>(args)...)] -> auto {
                std::apply([&](const auto&... a) -> auto { exec(s, a...); }, t);
            });
    }
    // NOLINTEND(cppcoreguidelines-missing-std-forward)

    // For a loadable extension or a custom function on this connection.
    [[nodiscard]] auto native() const -> sqlite3* {
        return conn_;
    }

private:
    struct StmtDeleter {
        void operator()(sqlite3_stmt* s) const noexcept {
            sqlite3_finalize(s);
        }
    };
    using StmtPtr = std::unique_ptr<sqlite3_stmt, StmtDeleter>;

    struct WriteGuard {
        Pool* pool = nullptr;
        explicit WriteGuard(Pool& p) : pool(&p) {
            pool->acquire_write();
        }
        ~WriteGuard() {
            if (pool != nullptr) {
                pool->release_write();
            }
        }
        WriteGuard(const WriteGuard&) = delete;
        auto operator=(const WriteGuard&) -> WriteGuard& = delete;
        WriteGuard(WriteGuard&&) = delete;
        auto operator=(WriteGuard&&) -> WriteGuard& = delete;
    };

    template<typename RowT, typename... Args>
    [[nodiscard]] auto run(std::string_view sql, Args&&... args) const -> std::vector<RowT> {
        sqlite3_stmt* raw_stmt = nullptr;
        // Passing the length: string_view does not guarantee a terminating NUL.
        if (sqlite3_prepare_v2(conn_, sql.data(), static_cast<int>(sql.size()), &raw_stmt, nullptr) != SQLITE_OK) {
            const std::string err = sqlite3_errmsg(conn_);
            throw std::runtime_error("db::sqlite: prepare failed: " + err + " (SQL: " + std::string(sql) + ")");
        }
        const StmtPtr stmt(raw_stmt);
        int idx = 1; // NOLINT(misc-const-correctness): incremented by the pack expansion
        (bind_arg(stmt.get(), idx++, std::forward<Args>(args)), ...);
        const int cols = sqlite3_column_count(stmt.get());
        std::vector<RowT> result;
        int rc = SQLITE_OK;
        while ((rc = sqlite3_step(stmt.get())) == SQLITE_ROW) {
            RowT row;
            row.reserve(static_cast<size_t>(cols));
            for (const auto i : std::views::iota(0, cols)) {
                const auto* txt = web::c_api::c_str(sqlite3_column_text(stmt.get(), i));
                if constexpr (std::is_same_v<RowT, NullableRow>) {
                    row.emplace_back(txt ? std::optional<std::string>(txt) : std::nullopt);
                } else {
                    row.emplace_back(txt ? txt : "");
                }
            }
            result.push_back(std::move(row));
        }
        if (rc != SQLITE_DONE) {
            // Snapshot errmsg before stmt's destructor calls sqlite3_finalize.
            const std::string err = sqlite3_errmsg(conn_);
            throw std::runtime_error("db::sqlite: step failed: " + err + " (SQL: " + std::string(sql) + ")");
        }
        return result;
    }

    Pool& pool_;
    std::optional<WriteGuard> write_lock_;
    sqlite3* conn_ = nullptr;
};

// ── Transaction ───────────────────────────────────────────────────────────────

// Rolls back on scope exit unless commit() was called. Must not outlive its Handle.
// IMMEDIATE takes the write lock now, so a read inside can't fail upgrading later.
class Transaction {
public:
    Transaction(Transaction&&) = delete;
    auto operator=(Transaction&&) -> Transaction& = delete;
    explicit Transaction(Handle<Write>& handle) : handle_(handle) {
        handle_.exec("BEGIN IMMEDIATE");
    }
    ~Transaction() {
        if (open_) {
            // A failed ROLLBACK means SQLite rolled back already (a full disk, say); nothing is left to undo.
            (void)handle_.try_exec("ROLLBACK");
        }
    }
    Transaction(const Transaction&) = delete;
    auto operator=(const Transaction&) -> Transaction& = delete;

    void commit() {
        handle_.exec("COMMIT");
        open_ = false;
    }

private:
    Handle<Write>& handle_;
    bool open_ = true;
};

// ── Backup ────────────────────────────────────────────────────────────────────

struct BackupOptions {
    std::filesystem::path dir;     // created if missing
    std::string prefix = "backup"; // files are <prefix>-<stamp>.db
    std::size_t keep = 14;         // newest N with this prefix are kept, older ones deleted
    bool daily = true;             // stamp is the UTC date, and an existing file for today means no new copy
};

// A consistent copy of the open database (VACUUM INTO), safe while the app is serving.
// Returns the new file, or nullopt when `daily` and today's copy already exists.
template<typename Intent>
auto backup(Handle<Intent>& h, const BackupOptions& o) -> std::optional<std::filesystem::path> {
    namespace fs = std::filesystem;
    fs::create_directories(o.dir);
    const auto now = std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now());
    const std::string stamp = o.daily ? std::format("{:%Y-%m-%d}", now) : std::format("{:%Y%m%d-%H%M%S}", now);
    fs::path file = o.dir / std::format("{}-{}.db", o.prefix, stamp);
    if (fs::exists(file)) {
        if (o.daily) {
            return std::nullopt;
        }
        throw std::runtime_error("db::sqlite::backup: " + file.string() + " exists");
    }
    // Create the backup inside a 0700 temp directory, chmod 0600, then rename into place
    // so there is never a world-readable window.
    std::string tmpl = (o.dir / ".backup-XXXXXX").string();
    if (::mkdtemp(tmpl.data()) == nullptr) {
        throw std::runtime_error("db::sqlite::backup: mkdtemp failed");
    }
    const fs::path tmp_dir(tmpl);
    struct DirCleanup {
        fs::path dir;
        explicit DirCleanup(fs::path d) : dir(std::move(d)) {}
        ~DirCleanup() {
            std::error_code ec;
            fs::remove_all(dir, ec);
        }
        DirCleanup(const DirCleanup&) = delete;
        auto operator=(const DirCleanup&) -> DirCleanup& = delete;
        DirCleanup(DirCleanup&&) = delete;
        auto operator=(DirCleanup&&) -> DirCleanup& = delete;
    };
    const DirCleanup cleanup(tmp_dir);
    const fs::path tmp_file = tmp_dir / file.filename();
    h.query("VACUUM INTO ?", tmp_file.string());
    fs::permissions(tmp_file, fs::perms::owner_read | fs::perms::owner_write, fs::perm_options::replace);
    fs::rename(tmp_file, file);
    auto kept = fs::directory_iterator(o.dir) | std::views::filter([&](const fs::directory_entry& e) -> bool {
                    return e.path().extension() == ".db" && e.path().filename().string().starts_with(o.prefix + "-");
                }) |
                std::views::transform([](const fs::directory_entry& e) -> fs::path { return e.path(); }) |
                std::ranges::to<std::vector<fs::path>>();
    std::ranges::sort(kept); // stamps sort by time
    // All but the newest o.keep.
    const auto stale = kept.size() > o.keep ? kept.size() - o.keep : 0;
    std::ranges::for_each(kept | std::views::take(stale), [](const fs::path& p) -> void { fs::remove(p); });
    return file;
}

} // namespace db::sqlite
#endif // REVET_DB_SQLITE

#endif
