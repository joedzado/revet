#ifndef REVET_DB_POSTGRES_HPP
#define REVET_DB_POSTGRES_HPP

#pragma once
#ifdef REVET_DB_POSTGRES
#include <algorithm>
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

class Pool {
public:
    Pool(std::string_view url, int size) {
        const auto conn_str = resolve_url(url);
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

    PGconn* acquire() {
        PGconn* c = nullptr;
        {
            std::unique_lock lock(mu_);
            cv_.wait(lock, [&] { return !conns_.empty(); });
            c = conns_.back();
            conns_.pop_back();
        }
        // A reset at release can fail while the server is down, so try again here.
        if (PQstatus(c) != CONNECTION_OK) {
            PQreset(c);
            if (PQstatus(c) != CONNECTION_OK) {
                std::string msg = PQerrorMessage(c);
                give_back(c);
                throw std::runtime_error("db::postgres: " + msg);
            }
        }
        return c;
    }
    void release(PGconn* c) {
        clean(c);
        give_back(c);
    }
    void acquire_write() {
        write_sem_.acquire();
    }
    void release_write() noexcept {
        write_sem_.release();
    }

private:
    // A connection must not carry a broken socket or an open transaction over to
    // the next borrower.
    static void clean(PGconn* c) {
        if (PQstatus(c) != CONNECTION_OK) {
            PQreset(c);
            return;
        }
        const auto status = PQtransactionStatus(c);
        if (status == PQTRANS_INTRANS || status == PQTRANS_INERROR) {
            PQclear(PQexec(c, "ROLLBACK"));
            if (PQtransactionStatus(c) != PQTRANS_IDLE) {
                PQreset(c);
            }
        } else if (status != PQTRANS_IDLE) {
            PQreset(c);
        }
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
    std::mutex mu_;
    std::condition_variable cv_;
    std::binary_semaphore write_sem_{1};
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
        return std::cmp_less(i, count_) ? std::string_view(PQgetvalue(res_, row_, static_cast<int>(i)))
                                        : std::string_view();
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

template<typename Intent = Read>
class Handle {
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
        return db::typed<Cols...>(query_nullable(sql, std::forward<Args>(args)...));
    }
    // First column of the first row; nullopt if there are no rows or it is NULL.
    template<typename T, typename... Args>
    auto scalar(std::string_view sql, Args&&... args) -> std::optional<T> {
        auto raw = query_nullable(sql, std::forward<Args>(args)...);
        if (raw.empty() || raw[0].empty() || !raw[0][0]) {
            return std::nullopt;
        }
        return db::detail::convert<T>(std::move(raw[0][0]), 0);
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

    // Async variants — run on the I/O pool, free the calling coroutine
    template<typename... Args>
    auto async_query(std::string_view sql, Args&&... args) {
        return web::run_on_io(
            [this, s = std::string(sql), t = std::tuple<std::decay_t<Args>...>(std::forward<Args>(args)...)]() {
                return std::apply([this, &s](const auto&... a) { return query(s, a...); }, t);
            });
    }

    template<typename... Args>
    auto async_query_nullable(std::string_view sql, Args&&... args) {
        return web::run_on_io(
            [this, s = std::string(sql), t = std::tuple<std::decay_t<Args>...>(std::forward<Args>(args)...)]() {
                return std::apply([this, &s](const auto&... a) { return query_nullable(s, a...); }, t);
            });
    }

    template<typename... Cols, typename... Args>
    auto async_query_as(std::string_view sql, Args&&... args) {
        return web::run_on_io(
            [this, s = std::string(sql), t = std::tuple<std::decay_t<Args>...>(std::forward<Args>(args)...)]() {
                return std::apply([this, &s](const auto&... a) { return query_as<Cols...>(s, a...); }, t);
            });
    }

    template<typename Fn, typename... Args>
    auto async_query_map(std::string_view sql, Fn fn, Args&&... args) {
        return web::run_on_io([this, s = std::string(sql), f = std::move(fn),
                               t = std::tuple<std::decay_t<Args>...>(std::forward<Args>(args)...)]() {
            return std::apply([this, &s, &f](const auto&... a) { return query_map(s, f, a...); }, t);
        });
    }

    template<typename T, typename... Args>
    auto async_scalar(std::string_view sql, Args&&... args) {
        return web::run_on_io(
            [this, s = std::string(sql), t = std::tuple<std::decay_t<Args>...>(std::forward<Args>(args)...)]() {
                return std::apply([this, &s](const auto&... a) { return scalar<T>(s, a...); }, t);
            });
    }

    template<typename... Args>
    auto async_exec(std::string_view sql, Args&&... args)
        requires std::is_same_v<Intent, Write>
    {
        return web::run_on_io(
            [this, s = std::string(sql), t = std::tuple<std::decay_t<Args>...>(std::forward<Args>(args)...)]() {
                std::apply([this, &s](const auto&... a) { exec(s, a...); }, t);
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
        const auto pg_sql = detail::positional_sql(sql);
        const std::vector<std::optional<std::string>> values{detail::to_nullable_pg_param(std::forward<Args>(args))...};
        const auto params =
            values | std::views::transform([](const auto& v) -> const char* { return v ? v->c_str() : nullptr; }) |
            std::ranges::to<std::vector<const char*>>();
        return ResultPtr(PQexecParams(conn_, pg_sql.c_str(), static_cast<int>(params.size()), nullptr, params.data(),
                                      nullptr, nullptr, 0));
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
                }
                row.emplace_back(PQgetvalue(res.get(), r, c));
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
class Transaction {
public:
    explicit Transaction(Handle<Write>& handle) : handle_(handle) {
        handle_.exec("BEGIN");
    }
    ~Transaction() {
        if (open_) {
            try {
                handle_.exec("ROLLBACK");
            } catch (...) {
                // Connection lost: the server has already rolled back, and the
                // pool resets the connection on release.
            }
        }
    }
    Transaction(const Transaction&) = delete;
    Transaction& operator=(const Transaction&) = delete;

    void commit() {
        handle_.exec("COMMIT");
        open_ = false;
    }

private:
    Handle<Write>& handle_;
    bool open_ = true;
};

} // namespace db::postgres
#endif // REVET_DB_POSTGRES

#endif
