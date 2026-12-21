#ifndef REVET_DB_POSTGRES_HPP
#define REVET_DB_POSTGRES_HPP

#pragma once
#ifdef REVET_DB_POSTGRES
#include <algorithm>
#include <array>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <format>
#include <functional>
#include <libpq-fe.h>
#include <memory>
#include <mutex>
#include <optional>
#include <ranges>
#include <revet/task.hpp>
#include <semaphore>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

#include "common.hpp"
#include "pg_params.hpp"

namespace db::postgres {

using Row = std::vector<std::string>;
using Result = std::vector<Row>;

// For columns where NULL and '' mean different things. query() returns both as "".
using NullableRow = std::vector<std::optional<std::string>>;
using NullableResult = std::vector<NullableRow>;

inline std::string resolve_url(std::string_view url) {
    if (url.starts_with("env:")) {
        const char* val = std::getenv(std::string(url.substr(4)).c_str());
        if (!val) {
            throw std::runtime_error(std::format("env var not set: {}", url.substr(4)));
        }
        return val;
    }
    return std::string(url);
}

// Statements a connection has prepared, by their SQL as the caller wrote it.
struct StatementCache {
    struct Hash {
        using is_transparent = void;
        auto operator()(std::string_view s) const noexcept -> std::size_t {
            return std::hash<std::string_view>{}(s);
        }
    };
    std::unordered_map<std::string, std::string, Hash, std::equal_to<>> names;
    unsigned long long next = 0;
};

class Pool {
public:
    // Statements with arguments are prepared once per connection and then run by name, which spares the
    // server a parse and plan each time. REVET_PG_PREPARE=0 turns this off, for a pooler that cannot keep
    // a session's prepared statements (PgBouncer in transaction mode before 1.21).
    Pool(std::string_view url, int size) {
        if (size <= 0) {
            throw std::invalid_argument("db::postgres: pool size must be positive");
        }
        const auto conn_str = resolve_url(url);
        const char* prep = std::getenv("REVET_PG_PREPARE");
        prepare_ = prep == nullptr || std::string_view(prep) != "0";
        conns_.reserve(size);
        try {
            std::generate_n(std::back_inserter(conns_), size, [&] {
                PGconn* c = PQconnectdb(conn_str.c_str());
                if (PQstatus(c) != CONNECTION_OK) {
                    std::string msg = PQerrorMessage(c);
                    PQfinish(c);
                    throw std::runtime_error("db::postgres: " + msg);
                }
                return c;
            });
            for (auto* c : conns_) {
                stmts_[c];
            }
        } catch (...) {
            // The destructor does not run when a constructor throws.
            close_all();
            throw;
        }
    }
    ~Pool() {
        close_all();
    }
    Pool(const Pool&) = delete;
    Pool& operator=(const Pool&) = delete;

    // Request-reentrant acquire: reuses a connection already leased by this request from this pool
    // to prevent pool self-deadlocks when helpers open nested handles. Leases live in the Pool
    // (not thread_local) so Handles destroyed on another thread after coroutine resume release cleanly.
    PGconn* acquire() {
        const auto owner = web::detail::lease_owner();
        PGconn* c = nullptr;
        {
            std::unique_lock lock(mu_);
            for (auto& lease : active_) {
                if (lease.owner == owner) {
                    ++lease.depth;
                    return lease.conn;
                }
            }
            cv_.wait(lock, [&] { return !conns_.empty(); });
            c = conns_.back();
            conns_.pop_back();
            active_.push_back({.conn = c, .owner = owner, .depth = 1});
        }
        // A reset at release can fail while the server is down, so try again here.
        if (PQstatus(c) != CONNECTION_OK) {
            reset(c);
            if (PQstatus(c) != CONNECTION_OK) {
                std::string msg = PQerrorMessage(c);
                release_entry(c);
                give_back(c);
                throw std::runtime_error("db::postgres: " + msg);
            }
        }
        return c;
    }
    void release(PGconn* c) {
        if (!release_entry(c)) {
            return;
        }
        clean(c);
        give_back(c);
    }
    [[nodiscard]] auto prepare() const noexcept -> bool {
        return prepare_;
    }
    // Only the connection's current holder touches its cache; the map's keys are fixed at construction.
    [[nodiscard]] auto statements(PGconn* c) -> StatementCache& {
        return stmts_.find(c)->second;
    }

    // Postgres uses MVCC for concurrent writers; no process-wide write semaphore needed.
    void acquire_write() noexcept {}
    void release_write() noexcept {}

private:
    struct ActiveLease {
        PGconn* conn = nullptr;
        web::detail::LeaseOwner owner{};
        int depth = 0;
    };
    // Decrements lease depth for `c`; returns true if this was the final lease and `c` should be returned.
    auto release_entry(PGconn* c) -> bool {
        const std::scoped_lock lock(mu_);
        const auto lease = std::ranges::find_if(
            active_, [&](const ActiveLease& l) -> bool { return l.conn == c; });
        if (lease != active_.end()) {
            if (--lease->depth > 0) {
                return false;
            }
            *lease = active_.back();
            active_.pop_back();
        }
        return true;
    }
    // A connection must not carry a broken socket or an open transaction over to
    // the next borrower.
    void clean(PGconn* c) {
        if (PQstatus(c) != CONNECTION_OK) {
            reset(c);
            return;
        }
        const auto status = PQtransactionStatus(c);
        if (status == PQTRANS_INTRANS || status == PQTRANS_INERROR) {
            PQclear(PQexec(c, "ROLLBACK"));
            if (PQtransactionStatus(c) != PQTRANS_IDLE) {
                reset(c);
            }
        } else if (status != PQTRANS_IDLE) {
            reset(c);
        }
    }

    // A new session has none of the old one's prepared statements.
    void reset(PGconn* c) {
        PQreset(c);
        statements(c).names.clear();
    }
    void give_back(PGconn* c) {
        {
            std::lock_guard lock(mu_);
            conns_.push_back(c);
        }
        cv_.notify_one();
    }
    void close_all() {
        for (auto c : conns_) {
            PQfinish(c);
        }
        conns_.clear();
    }

    std::vector<PGconn*> conns_;
    std::vector<ActiveLease> active_;
    std::unordered_map<PGconn*, StatementCache> stmts_;
    bool prepare_ = true;
    std::mutex mu_;
    std::condition_variable cv_;
};

// ── Handle<Intent> ────────────────────────────────────────────────────────────

// One result row, read in place by the function given to query_map; valid only during that
// call. The same interface as db::sqlite::Columns. Postgres sends every value as text, so
// integer(i) and real(i) never hold a value and the reader parses text(i).
class Columns {
public:
    Columns(const PGresult* res, int row) : res_(res), row_(row), count_(PQnfields(res)) {}

    [[nodiscard]] auto size() const -> size_t {
        return static_cast<size_t>(count_);
    }
    // "" for NULL and for a column the row does not have.
    [[nodiscard]] auto text(size_t i) const -> std::string_view {
        if (!std::cmp_less(i, count_)) {
            return {};
        }
        const int col = static_cast<int>(i);
        if (PQgetisnull(res_, row_, col) != 0) {
            return {};
        }
        return {PQgetvalue(res_, row_, col), static_cast<size_t>(PQgetlength(res_, row_, col))};
    }
    [[nodiscard]] auto empty(size_t i) const -> bool {
        return text(i).empty();
    }
    [[nodiscard]] static auto integer(size_t /*i*/) -> std::optional<std::int64_t> {
        return std::nullopt;
    }
    [[nodiscard]] static auto real(size_t /*i*/) -> std::optional<double> {
        return std::nullopt;
    }

private:
    const PGresult* res_;
    int row_;
    int count_;
};

class Transaction;

template<typename Intent = Read>
class Handle {
    friend class Transaction;

public:
    Handle(Pool& pool) : pool_(pool) {
        if constexpr (std::is_same_v<Intent, Write>) {
            write_lock_.emplace(pool_);
        }
        conn_ = pool_.acquire();
    }
    ~Handle() {
        if (conn_ != nullptr) {
            pool_.release(conn_);
        }
    }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;

    // SQL with no arguments is sent verbatim: ? is not treated as a placeholder.
    Result query(std::string_view sql) {
        return extract<Row>(run(sql));
    }

    template<typename... Args>
    Result query(std::string_view sql, Args&&... args) {
        return extract<Row>(run(sql, std::forward<Args>(args)...));
    }

    NullableResult query_nullable(std::string_view sql) {
        return extract<NullableRow>(run(sql));
    }

    template<typename... Args>
    NullableResult query_nullable(std::string_view sql, Args&&... args) {
        return extract<NullableRow>(run(sql, std::forward<Args>(args)...));
    }

    // Typed results. NULL needs std::optional<T>; a bad value throws.
    //   for (auto [id, total] : h.query_as<std::string, double>("select id, sum(x) from t group by id")) ...
    //   auto n = h.scalar<int64_t>("select count(*) from t").value_or(0);
    template<typename... Cols, typename... Args>
    auto query_as(std::string_view sql, Args&&... args) -> std::vector<std::tuple<Cols...>> {
        const ResultPtr res = run(sql, std::forward<Args>(args)...);
        check(res);
        const int rows = PQntuples(res.get());
        const int cols = PQnfields(res.get());
        std::vector<std::tuple<Cols...>> out;
        out.reserve(static_cast<size_t>(rows));
        for (int r = 0; r < rows; ++r) {
            if (static_cast<size_t>(cols) < sizeof...(Cols)) {
                throw std::runtime_error(
                    std::format("db: expected {} columns, got {}", sizeof...(Cols), cols));
            }
            int i = 0;
            // Braces evaluate left to right, so each column is read once, in order.
            out.push_back(std::tuple<Cols...>{pg_col_as<Cols>(res.get(), r, i++)...});
        }
        return out;
    }
    // First column of the first row; nullopt if there are no rows or it is NULL.
    template<typename T, typename... Args>
    auto scalar(std::string_view sql, Args&&... args) -> std::optional<T> {
        const ResultPtr res = run(sql, std::forward<Args>(args)...);
        check(res);
        if (PQntuples(res.get()) == 0 || PQnfields(res.get()) == 0 || PQgetisnull(res.get(), 0, 0) != 0) {
            return std::nullopt;
        }
        const std::string_view sv(PQgetvalue(res.get(), 0, 0), static_cast<size_t>(PQgetlength(res.get(), 0, 0)));
        return db::detail::convert_sv<T>(sv, 0);
    }

    // Each row is handed to fn as a Columns, and what fn returns is collected.
    //   auto names = h.query_map("select name from t", [](const auto& c) { return std::string(c.text(0)); });
    template<typename Fn, typename... Args>
    auto query_map(std::string_view sql, Fn fn, Args&&... args)
        -> std::vector<std::invoke_result_t<Fn&, const Columns&>> {
        const ResultPtr res = run(sql, std::forward<Args>(args)...);
        check(res);
        const int rows = PQntuples(res.get());
        std::vector<std::invoke_result_t<Fn&, const Columns&>> out;
        out.reserve(static_cast<size_t>(rows));
        for (auto r : std::views::iota(0, rows)) {
            const Columns row(res.get(), r);
            out.push_back(std::invoke(fn, row));
        }
        return out;
    }

    template<typename... Args>
    void exec(std::string_view sql, Args&&... args)
        requires std::is_same_v<Intent, Write>
    {
        // A failed statement throws, as query() does.
        check(run(sql, std::forward<Args>(args)...));
    }

    template<typename T>
    static auto own_async_arg(T&& arg) -> decltype(auto) {
        using U = std::remove_cvref_t<T>;
        if constexpr (std::is_same_v<U, std::string_view>) {
            return std::string(arg);
        } else if constexpr (std::is_same_v<U, const char*> || std::is_same_v<U, char*>) {
            return arg == nullptr ? std::optional<std::string>{} : std::optional<std::string>(arg);
        } else if constexpr (std::is_same_v<U, std::optional<std::string_view>>) {
            return arg ? std::optional<std::string>(*arg) : std::optional<std::string>{};
        } else {
            return std::forward<T>(arg);
        }
    }

    // Async variants — run on the I/O pool, free the calling coroutine
    template<typename... Args>
    auto async_query(std::string_view sql, Args&&... args) {
        return web::run_on_io(
            [this, s = std::string(sql), t = std::make_tuple(own_async_arg(std::forward<Args>(args))...)]() {
                return std::apply([&](const auto&... a) { return query(s, a...); }, t);
            });
    }

    template<typename... Args>
    auto async_query_nullable(std::string_view sql, Args&&... args) {
        return web::run_on_io(
            [this, s = std::string(sql), t = std::make_tuple(own_async_arg(std::forward<Args>(args))...)]() {
                return std::apply([&](const auto&... a) { return query_nullable(s, a...); }, t);
            });
    }

    template<typename... Cols, typename... Args>
    auto async_query_as(std::string_view sql, Args&&... args) {
        return web::run_on_io(
            [this, s = std::string(sql), t = std::make_tuple(own_async_arg(std::forward<Args>(args))...)]() {
                return std::apply([&](const auto&... a) { return query_as<Cols...>(s, a...); }, t);
            });
    }

    template<typename Fn, typename... Args>
    auto async_query_map(std::string_view sql, Fn fn, Args&&... args) {
        return web::run_on_io([this, s = std::string(sql), f = std::move(fn),
                               t = std::make_tuple(own_async_arg(std::forward<Args>(args))...)]() {
            return std::apply([&](const auto&... a) { return query_map(s, f, a...); }, t);
        });
    }

    template<typename T, typename... Args>
    auto async_scalar(std::string_view sql, Args&&... args) {
        return web::run_on_io(
            [this, s = std::string(sql), t = std::make_tuple(own_async_arg(std::forward<Args>(args))...)]() {
                return std::apply([&](const auto&... a) { return scalar<T>(s, a...); }, t);
            });
    }

    template<typename... Args>
    auto async_exec(std::string_view sql, Args&&... args)
        requires std::is_same_v<Intent, Write>
    {
        return web::run_on_io(
            [this, s = std::string(sql), t = std::make_tuple(own_async_arg(std::forward<Args>(args))...)]() {
                std::apply([&](const auto&... a) { exec(s, a...); }, t);
            });
    }

private:
    struct ResultDeleter {
        void operator()(PGresult* r) const {
            PQclear(r);
        }
    };
    using ResultPtr = std::unique_ptr<PGresult, ResultDeleter>;

    ResultPtr run(std::string_view sql) {
        // string_view does not guarantee a terminating NUL.
        return ResultPtr(PQexec(conn_, std::string(sql).c_str()));
    }

    template<typename... Args>
    ResultPtr run(std::string_view sql, Args&&... args) {
        const std::array<std::optional<std::string>, sizeof...(Args)> values{
            detail::to_nullable_pg_param(std::forward<Args>(args))...};
        // The text format ends at a NUL, so the server would store or compare a shortened value.
        if (std::ranges::any_of(values, [](const auto& v) -> bool { return v && v->contains('\0'); })) {
            throw std::invalid_argument("db::postgres: a text parameter contains a NUL byte");
        }
        std::array<const char*, sizeof...(Args)> params{};
        std::ranges::transform(values, params.begin(),
                               [](const auto& v) -> const char* { return v ? v->c_str() : nullptr; });
        constexpr auto n = static_cast<int>(sizeof...(Args));
        if (!pool_.prepare()) {
            return ResultPtr(PQexecParams(conn_, detail::positional_sql(sql).c_str(), n, nullptr, params.data(),
                                          nullptr, nullptr, 0));
        }
        auto& cache = pool_.statements(conn_);
        auto it = cache.names.find(sql);
        if (it == cache.names.end()) {
            constexpr std::size_t k_max_statements = 512;
            if (cache.names.size() >= k_max_statements) {
                if (PQtransactionStatus(conn_) != PQTRANS_IDLE) {
                    // Inside a transaction (possibly aborted), cannot safely DEALLOCATE ALL; run uncached.
                    return ResultPtr(PQexecParams(conn_, detail::positional_sql(sql).c_str(), n, nullptr,
                                                  params.data(), nullptr, nullptr, 0));
                }
                const ResultPtr dealloc(PQexec(conn_, "DEALLOCATE ALL"));
                if (PQresultStatus(dealloc.get()) != PGRES_COMMAND_OK) {
                    return ResultPtr(PQexecParams(conn_, detail::positional_sql(sql).c_str(), n, nullptr,
                                                  params.data(), nullptr, nullptr, 0));
                }
                cache.names.clear();
            }
            auto name = std::format("revet_{}", cache.next++);
            ResultPtr prep(PQprepare(conn_, name.c_str(), detail::positional_sql(sql).c_str(), n, nullptr));
            if (PQresultStatus(prep.get()) != PGRES_COMMAND_OK) {
                return prep; // check() throws the server's message
            }
            it = cache.names.emplace(std::string(sql), std::move(name)).first;
        }
        ResultPtr res(PQexecPrepared(conn_, it->second.c_str(), n, params.data(), nullptr, nullptr, 0));
        if (const auto st = PQresultStatus(res.get()); st != PGRES_TUPLES_OK && st != PGRES_COMMAND_OK) {
            // After a schema change the server may refuse the old statement ("cached plan must not change
            // result type"). Forget it, so the next call prepares it again.
            const char* code = res ? PQresultErrorField(res.get(), PG_DIAG_SQLSTATE) : nullptr;
            if (code != nullptr && std::string_view(code) == "0A000") {
                if (PQtransactionStatus(conn_) == PQTRANS_IDLE) {
                    PQclear(PQexec(conn_, std::format("DEALLOCATE {}", it->second).c_str()));
                }
                cache.names.erase(it);
            }
        }
        return res;
    }

    template<typename T>
    static auto pg_col_as(const PGresult* res, int row, int col) -> T {
        if constexpr (db::detail::is_optional<T>::value) {
            if (PQgetisnull(res, row, col) != 0) {
                return std::nullopt;
            }
            const std::string_view sv(PQgetvalue(res, row, col), static_cast<size_t>(PQgetlength(res, row, col)));
            return db::detail::convert_sv<typename T::value_type>(sv, static_cast<size_t>(col));
        } else {
            if (PQgetisnull(res, row, col) != 0) {
                return db::detail::convert<T>(std::nullopt, static_cast<size_t>(col));
            }
            const std::string_view sv(PQgetvalue(res, row, col), static_cast<size_t>(PQgetlength(res, row, col)));
            return db::detail::convert_sv<T>(sv, static_cast<size_t>(col));
        }
    }

    // Throws the server's message unless res is a finished command or a set of rows.
    void check(const ResultPtr& res) const {
        const auto status = PQresultStatus(res.get());
        if (status != PGRES_TUPLES_OK && status != PGRES_COMMAND_OK) {
            // A lost connection can give a null result, which has no message of its own.
            std::string msg = res ? PQresultErrorMessage(res.get()) : "";
            if (msg.empty()) {
                msg = PQerrorMessage(conn_);
            }
            throw std::runtime_error(msg);
        }
    }

    template<typename RowT>
    std::vector<RowT> extract(const ResultPtr& res) const {
        check(res);
        const int rows = PQntuples(res.get()), cols = PQnfields(res.get());
        std::vector<RowT> result;
        result.reserve(static_cast<size_t>(rows));
        for (auto r : std::views::iota(0, rows)) {
            RowT row;
            row.reserve(static_cast<size_t>(cols));
            for (auto c : std::views::iota(0, cols)) {
                if constexpr (std::is_same_v<RowT, NullableRow>) {
                    if (PQgetisnull(res.get(), r, c)) {
                        row.emplace_back(std::nullopt);
                        continue;
                    }
                    row.emplace_back(std::string(PQgetvalue(res.get(), r, c),
                                                 static_cast<size_t>(PQgetlength(res.get(), r, c))));
                } else {
                    row.emplace_back(PQgetvalue(res.get(), r, c),
                                     static_cast<size_t>(PQgetlength(res.get(), r, c)));
                }
            }
            result.push_back(std::move(row));
        }
        return result;
    }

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

    Pool& pool_;
    std::optional<WriteGuard> write_lock_;
    PGconn* conn_ = nullptr;
};

// ── Transaction ───────────────────────────────────────────────────────────────

// Rolls back on scope exit unless commit() was called. Must not outlive its Handle.
// Inside another transaction on the same connection (a helper called in the same request) it is a savepoint:
// rolling back undoes only its own work, and nothing is stored until the outer one commits.
class Transaction {
public:
    explicit Transaction(Handle<Write>& handle)
        : handle_(handle), nested_(PQtransactionStatus(handle.conn_) != PQTRANS_IDLE) {
        handle_.exec(nested_ ? "SAVEPOINT revet_tx" : "BEGIN");
    }
    ~Transaction() {
        if (open_) {
            try {
                if (nested_) {
                    handle_.exec("ROLLBACK TO SAVEPOINT revet_tx");
                    handle_.exec("RELEASE SAVEPOINT revet_tx");
                } else {
                    handle_.exec("ROLLBACK");
                }
            } catch (...) {
                // Connection lost: the server has already rolled back, and the
                // pool resets the connection on release.
            }
        }
    }
    Transaction(const Transaction&) = delete;
    Transaction& operator=(const Transaction&) = delete;

    // Throws if nothing was stored.
    void commit() {
        const auto res = handle_.run(nested_ ? "RELEASE SAVEPOINT revet_tx" : "COMMIT");
        handle_.check(res);
        open_ = false;
        // After a failed statement the server answers COMMIT with a rollback, and calls that a success.
        if (std::string_view(PQcmdStatus(res.get())) == "ROLLBACK") {
            throw std::runtime_error("db::postgres: rolled back, because a statement in the transaction failed");
        }
    }

private:
    Handle<Write>& handle_;
    bool nested_ = false;
    bool open_ = true;
};

} // namespace db::postgres
#endif // REVET_DB_POSTGRES

#endif
