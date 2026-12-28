#ifndef REVET_DB_SQLITE_HPP
#define REVET_DB_SQLITE_HPP

#pragma once
#ifdef REVET_DB_SQLITE
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <fcntl.h>
#include <filesystem>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <revet/log.hpp>
#include <revet/task.hpp>
#include <semaphore>
#include <span>
#include <sqlite3.h>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <tuple>
#include <type_traits>
#include <unistd.h>
#include <unordered_map>
#include <utility>
#include <vector>

#include "../c_api.hpp"
#include "../detail/timing.hpp"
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
// The SQLite version this build bundles (cmake/sqlite_bundled.cmake), or "" when it links another
// engine: libsql or turso.
[[nodiscard]] constexpr auto bundled_version() noexcept -> std::string_view {
#ifdef REVET_SQLITE_BUNDLED
    return REVET_SQLITE_BUNDLED;
#else
    return "";
#endif
}
// The linked library's own version string.
[[nodiscard]] inline auto engine_version() -> std::string {
    const char* v = sqlite3_libversion();
    return v != nullptr ? v : "";
}

inline void check_bind(sqlite3_stmt* stmt, int rc) {
    if (rc != SQLITE_OK) {
        const char* msg = sqlite3_errmsg(sqlite3_db_handle(stmt));
        throw std::runtime_error("db::sqlite: bind failed (" + std::to_string(rc) + "): " +
                                 (msg != nullptr ? msg : "unknown"));
    }
}

template<typename T>
inline void bind_arg(sqlite3_stmt* stmt, int idx, T&& arg) {
    using U = std::remove_cvref_t<T>;
    if constexpr (std::is_same_v<U, std::nullopt_t> || std::is_same_v<U, std::nullptr_t>) {
        check_bind(stmt, sqlite3_bind_null(stmt, idx));
    } else if constexpr (db::detail::is_optional<U>::value) {
        if (arg) {
            bind_arg(stmt, idx, *arg);
        } else {
            check_bind(stmt, sqlite3_bind_null(stmt, idx));
        }
    } else if constexpr (std::is_same_v<U, const char*> || std::is_same_v<U, char*>) {
        if (arg == nullptr) {
            check_bind(stmt, sqlite3_bind_null(stmt, idx));
        } else {
            const std::string_view sv(arg);
            if (sv.size() > static_cast<size_t>(std::numeric_limits<int>::max())) {
                throw std::length_error("db::sqlite: text parameter too large");
            }
            check_bind(stmt, sqlite3_bind_text(stmt, idx, web::c_api::non_null_cstr(sv), static_cast<int>(sv.size()),
                                               SQLITE_TRANSIENT));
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
    } else if constexpr (std::is_convertible_v<U, std::string_view>) {
        const std::string_view sv(arg);
        if (sv.size() > static_cast<size_t>(std::numeric_limits<int>::max())) {
            throw std::length_error("db::sqlite: text parameter too large");
        }
        check_bind(stmt, sqlite3_bind_text(stmt, idx, web::c_api::non_null_cstr(sv), static_cast<int>(sv.size()),
                                           SQLITE_TRANSIENT));
    } else if constexpr (requires { arg.to_string(); }) {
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

// Binds args to ?1..?N. A parameter left out is NULL; an argument with no parameter is an error
// (it used to be dropped silently, hiding a wrong query or a wrong call).
template<typename... Args>
inline void bind_all(sqlite3_stmt* stmt, std::string_view sql, Args&&... args) {
    const int want = sqlite3_bind_parameter_count(stmt);
    if (std::cmp_greater(sizeof...(Args), want)) {
        throw std::invalid_argument(
            std::format("db::sqlite: query takes {} parameters, {} given (SQL: {})", want, sizeof...(Args), sql));
    }
    int idx = 1; // NOLINT(misc-const-correctness): incremented by the pack expansion
    (bind_arg(stmt, idx++, std::forward<Args>(args)), ...);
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

// How many prepared statements each connection keeps for reuse, by SQL text (default 128).
// Read when a pool opens its connections; 0 prepares every statement afresh.
inline auto statement_cache_capacity() -> std::size_t& {
    static std::size_t capacity = 128;
    return capacity;
}

// How much of the database file each connection maps into memory for reads, in bytes
// (address space, not RAM); 0, the default and SQLite's own, maps nothing. Read when a pool
// opens its connections. Mapped pages are read in place instead of being copied through
// read(): that is faster for reads over a large file on a quiet database and slower when
// many threads read while others write, so measure before turning it on. With mapping on,
// a disk I/O error while reading raises a signal instead of returning an error.
inline auto mmap_size() -> std::int64_t& {
    static std::int64_t bytes = 0;
    return bytes;
}

namespace detail {

// Counts statements that may have changed the schema, in any pool of this process. A
// connection drops its cached statements when the count has moved: SQLite re-prepares a
// stale statement by itself, but not every engine does.
inline auto schema_generation() noexcept -> std::atomic<std::uint64_t>& {
    static std::atomic<std::uint64_t> generation{0};
    return generation;
}

// Whether sql, by its first keyword, leaves the schema alone. Anything unrecognized counts
// as a schema change, which costs one re-prepare and is never wrong.
constexpr auto keeps_schema(std::string_view sql) -> bool {
    // Leading blanks, parentheses and comments.
    while (!sql.empty()) {
        if (sql.front() == ' ' || sql.front() == '\t' || sql.front() == '\n' || sql.front() == '\r' ||
            sql.front() == '(') {
            sql.remove_prefix(1);
        } else if (sql.starts_with("--")) {
            const auto eol = sql.find('\n');
            sql.remove_prefix(eol == std::string_view::npos ? sql.size() : eol + 1);
        } else if (sql.starts_with("/*")) {
            const auto close = sql.find("*/", 2);
            sql.remove_prefix(close == std::string_view::npos ? sql.size() : close + 2);
        } else {
            break;
        }
    }
    constexpr std::array<std::string_view, 15> k_plain = {"select",   "insert",    "update",  "delete",  "replace",
                                                          "with",     "values",    "begin",   "commit",  "end",
                                                          "rollback", "savepoint", "release", "explain", "pragma"};
    const auto lower = [](char c) -> char { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + ('a' - 'A')) : c; };
    const auto word_char = [](char c) -> bool {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
    };
    for (const std::string_view word : k_plain) {
        if (sql.size() < word.size()) {
            continue;
        }
        bool match = true;
        for (std::size_t i = 0; i < word.size(); ++i) {
            if (lower(sql[i]) != word[i]) {
                match = false;
                break;
            }
        }
        if (!match) {
            continue;
        }
        // The keyword must end there: "selection" is not "select".
        const std::string_view rest = sql.substr(word.size());
        if (rest.empty() || !word_char(rest.front())) {
            return true;
        }
    }
    return false;
}
static_assert(keeps_schema("select 1") && keeps_schema("  SELECT 1") && keeps_schema("-- note\n/* x */ (Select 1)"));
static_assert(keeps_schema("INSERT INTO t VALUES (1)") && keeps_schema("with a as (select 1) select * from a"));
static_assert(keeps_schema("BEGIN IMMEDIATE") && keeps_schema("COMMIT") && keeps_schema("pragma foreign_keys"));
static_assert(!keeps_schema("create table t (a)") && !keeps_schema("DROP TABLE t") &&
              !keeps_schema("alter table t add b"));
static_assert(!keeps_schema("attach 'x' as y") && !keeps_schema("vacuum") && !keeps_schema("") &&
              !keeps_schema("selection"));

// Marks the schema as possibly changed once the statement has run, whether or not it succeeded.
class SchemaWatch {
public:
    explicit SchemaWatch(bool may_change) noexcept : may_change_(may_change) {}
    ~SchemaWatch() {
        if (may_change_) {
            schema_generation().fetch_add(1, std::memory_order_relaxed);
        }
    }
    SchemaWatch(const SchemaWatch&) = delete;
    auto operator=(const SchemaWatch&) -> SchemaWatch& = delete;
    SchemaWatch(SchemaWatch&&) = delete;
    auto operator=(SchemaWatch&&) -> SchemaWatch& = delete;

private:
    bool may_change_;
};

// One connection's prepared statements, keyed by SQL text, least recently used evicted.
// A connection serves one request at a time, so there is no locking.
//
// Everything lives in two arrays: `slots_` holds each statement with its text and its links in the
// order of use, and `index_` maps a text's hash to its slot. A lookup reads one index cell and one
// slot, a full cache drops the slot at the end of the order and reuses it in place, and a slot's
// text keeps its buffer, so a cache that churns allocates nothing once it has filled.
class StmtCache {
public:
    struct Entry {
        sqlite3_stmt* stmt = nullptr; // null for a script
        bool script = false;          // more than one statement: only sqlite3_exec runs all of it
    };

    explicit StmtCache(std::size_t capacity) : capacity_(capacity) {}
    ~StmtCache() {
        clear();
    }
    StmtCache(const StmtCache&) = delete;
    auto operator=(const StmtCache&) -> StmtCache& = delete;
    StmtCache(StmtCache&&) = delete;
    auto operator=(StmtCache&&) -> StmtCache& = delete;

    [[nodiscard]] auto enabled() const noexcept -> bool {
        return capacity_ != 0;
    }
    // Drops the idle statements if the schema may have changed since they were prepared.
    void sync() {
        const std::uint64_t now = schema_generation().load(std::memory_order_relaxed);
        if (now == generation_) {
            return;
        }
        generation_ = now;
        for (std::uint32_t at = head_; at != k_nil;) {
            const std::uint32_t next = slot(at).next;
            if (idle(slot(at).entry)) {
                drop(at); // a statement mid-run stays until its run ends
            }
            at = next;
        }
    }
    // Makes the next sync() drop the idle statements, whatever the schema's generation.
    void expire() noexcept {
        generation_ = k_expired;
    }
    // The entry for sql, now the most recently used, or nullptr. The pointer holds until the next put().
    auto find(std::string_view sql) -> Entry* {
        const std::uint32_t at = locate(sql, hash_of(sql));
        if (at == k_nil) {
            return nullptr;
        }
        to_front(at);
        return &slot(at).entry;
    }
    // Keeps stmt and owns it from then on. At capacity the least recently used idle statement
    // makes room; false, with stmt left to the caller, when every statement is mid-run.
    [[nodiscard]] auto put(std::string_view sql, sqlite3_stmt* stmt, bool script) -> bool {
        const std::uint64_t h = hash_of(sql);
        if (const std::uint32_t same = locate(sql, h); same != k_nil) {
            // The statement it replaces may be stepping in an outer call: leave both to the caller.
            if (!idle(slot(same).entry)) {
                return false;
            }
            drop(same);
        }
        if (count_ >= capacity_) {
            // The order runs from the statement used last to the one used longest ago, so the victim
            // is the first idle one from its end: the last slot itself unless that one is mid-run.
            std::uint32_t victim = tail_;
            while (victim != k_nil && !idle(slot(victim).entry)) {
                victim = slot(victim).prev;
            }
            if (victim == k_nil) {
                return false;
            }
            drop(victim);
        }
        std::uint32_t at = free_;
        if (at != k_nil) {
            free_ = slot(at).next;
        } else {
            if (slots_.empty()) {
                slots_.reserve(std::min<std::size_t>(capacity_, k_reserve_max));
            }
            at = static_cast<std::uint32_t>(slots_.size());
            slots_.emplace_back();
        }
        Slot& s = slot(at);
        s.sql.assign(sql); // a reused slot keeps its buffer
        s.entry = Entry{.stmt = stmt, .script = script};
        s.hash = h;
        s.prev = k_nil;
        s.next = head_;
        if (head_ != k_nil) {
            slot(head_).prev = at;
        } else {
            tail_ = at;
        }
        head_ = at;
        ++count_;
        if ((count_ * 2) > index_.size()) {
            rehash(std::max<std::size_t>(16, std::bit_ceil(count_ * 4)));
        } else {
            index_insert(at);
        }
        return true;
    }
    void clear() noexcept {
        for (std::uint32_t at = head_; at != k_nil; at = slot(at).next) {
            sqlite3_finalize(slot(at).entry.stmt);
        }
        slots_.clear();
        index_.clear();
        head_ = tail_ = free_ = k_nil;
        count_ = 0;
    }

private:
    static constexpr std::uint32_t k_nil = std::numeric_limits<std::uint32_t>::max();
    static constexpr std::uint64_t k_expired = std::numeric_limits<std::uint64_t>::max();
    // Slots are reserved up front to this many, so the entry find() hands out does not move while the
    // cache fills; past it the array grows like any vector.
    static constexpr std::size_t k_reserve_max = 4096;

    struct Slot {
        std::string sql;
        Entry entry;
        std::uint64_t hash = 0;
        std::uint32_t prev = k_nil; // toward the most recently used
        std::uint32_t next = k_nil; // toward the least recently used; the free list reuses it
    };

    // NOLINTBEGIN(cppcoreguidelines-pro-bounds-avoid-unchecked-container-access)
    auto slot(std::uint32_t at) noexcept -> Slot& {
        return slots_[at];
    }
    static auto hash_of(std::string_view sql) noexcept -> std::uint64_t {
        return std::hash<std::string_view>{}(sql);
    }
    static auto idle(const Entry& entry) noexcept -> bool {
        return entry.stmt == nullptr || sqlite3_stmt_busy(entry.stmt) == 0;
    }
    [[nodiscard]] auto mask() const noexcept -> std::size_t {
        return index_.size() - 1;
    }
    // The slot holding sql, or k_nil. Index cells hold a slot number plus one; zero is empty.
    auto locate(std::string_view sql, std::uint64_t h) noexcept -> std::uint32_t {
        if (index_.empty()) {
            return k_nil;
        }
        for (std::size_t i = h & mask();; i = (i + 1) & mask()) {
            const std::uint32_t cell = index_[i];
            if (cell == 0) {
                return k_nil;
            }
            const Slot& s = slots_[cell - 1];
            if (s.hash == h && s.sql == sql) {
                return cell - 1;
            }
        }
    }
    void index_insert(std::uint32_t at) noexcept {
        std::size_t i = slot(at).hash & mask();
        while (index_[i] != 0) {
            i = (i + 1) & mask();
        }
        index_[i] = at + 1;
    }
    void rehash(std::size_t size) {
        index_.assign(size, 0);
        for (std::uint32_t at = head_; at != k_nil; at = slot(at).next) {
            index_insert(at);
        }
    }
    // Removes a slot's cell and moves later cells of the same run back, so no lookup stops early.
    void index_erase(std::uint32_t at) noexcept {
        std::size_t i = slot(at).hash & mask();
        while (index_[i] != at + 1) {
            i = (i + 1) & mask();
        }
        for (std::size_t j = (i + 1) & mask(); index_[j] != 0; j = (j + 1) & mask()) {
            const std::size_t home = slots_[index_[j] - 1].hash & mask();
            // The cell at j may move to the hole at i only if its home is not inside (i, j].
            if (((j - home) & mask()) >= ((j - i) & mask())) {
                index_[i] = index_[j];
                i = j;
            }
        }
        index_[i] = 0;
    }
    void unlink(std::uint32_t at) noexcept {
        const Slot& s = slot(at);
        (s.prev != k_nil ? slot(s.prev).next : head_) = s.next;
        (s.next != k_nil ? slot(s.next).prev : tail_) = s.prev;
    }
    void to_front(std::uint32_t at) noexcept {
        if (at == head_) {
            return;
        }
        unlink(at);
        Slot& s = slot(at);
        s.prev = k_nil;
        s.next = head_;
        slot(head_).prev = at;
        head_ = at;
    }
    // Finalizes a slot's statement and puts the slot on the free list.
    void drop(std::uint32_t at) noexcept {
        sqlite3_finalize(slot(at).entry.stmt);
        index_erase(at);
        unlink(at);
        Slot& s = slot(at);
        s.entry = Entry{};
        s.prev = k_nil;
        s.next = free_;
        free_ = at;
        --count_;
    }
    // NOLINTEND(cppcoreguidelines-pro-bounds-avoid-unchecked-container-access)

    std::vector<Slot> slots_;
    std::vector<std::uint32_t> index_;
    std::uint32_t head_ = k_nil; // most recently used
    std::uint32_t tail_ = k_nil; // least recently used
    std::uint32_t free_ = k_nil; // slots left by dropped statements
    std::size_t count_ = 0;
    std::size_t capacity_;
    std::uint64_t generation_ = schema_generation().load(std::memory_order_relaxed);
};

// A connection and its statements; the statements are finalized before the connection closes.
struct Conn {
    sqlite3* db = nullptr;
    StmtCache stmts{statement_cache_capacity()};
    // Write handles open on this connection (nested handles of one request share it).
    int writers = 0;
    // Whether the raw connection was handed out since this one was leased: it may write at any time.
    bool raw_taken = false;

    // Begins the transaction of Handle::read_tx; false if one is open already, or if something
    // on this connection may write: the transaction would then hold its writes back.
    [[nodiscard]] auto begin_read() -> bool {
        if (writers > 0 || raw_taken || sqlite3_get_autocommit(db) == 0) {
            return false;
        }
        read_generation_ = schema_generation().load(std::memory_order_relaxed);
        if (!step_cached(begin_, "BEGIN")) {
            throw std::runtime_error(std::string("db::sqlite: cannot begin a read transaction: ") + sqlite3_errmsg(db));
        }
        reading_ = true;
        return true;
    }
    // Ends that transaction, if it is still open.
    void end_read() noexcept {
        if (!std::exchange(reading_, false)) {
            return;
        }
        if (sqlite3_get_autocommit(db) == 0 && !step_cached(commit_, "COMMIT")) {
            (void)sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr);
        }
        if (schema_generation().load(std::memory_order_relaxed) != read_generation_) {
            stmts.expire(); // some may be prepared against the snapshot's older schema
        }
    }
    // The caller gets the raw connection and may begin its own transaction.
    [[nodiscard]] auto take_raw() noexcept -> sqlite3* {
        end_read();
        raw_taken = true;
        return db;
    }

    Conn() = default;
    ~Conn() {
        stmts.clear();
        sqlite3_finalize(begin_);
        sqlite3_finalize(commit_);
        if (db != nullptr) {
            sqlite3_close(db);
        }
    }
    Conn(const Conn&) = delete;
    auto operator=(const Conn&) -> Conn& = delete;
    Conn(Conn&&) = delete;
    auto operator=(Conn&&) -> Conn& = delete;

private:
    [[nodiscard]] auto step_cached(sqlite3_stmt*& stmt, const char* sql) const noexcept -> bool {
        if (stmt == nullptr &&
            sqlite3_prepare_v3(db, sql, -1, SQLITE_PREPARE_PERSISTENT, &stmt, nullptr) != SQLITE_OK) {
            return false;
        }
        const int rc = sqlite3_step(stmt);
        (void)sqlite3_reset(stmt);
        return rc == SQLITE_DONE;
    }

    bool reading_ = false;
    std::uint64_t read_generation_ = 0;
    sqlite3_stmt* begin_ = nullptr;
    sqlite3_stmt* commit_ = nullptr;
};

template<typename T>
concept Awaitable = requires(T& t) { t.await_ready(); };

// A statement for one run: a cached one is reset for its next use, any other is finalized.
class StmtLease {
public:
    StmtLease(sqlite3_stmt* stmt, bool cached) noexcept : stmt_(stmt), cached_(cached) {}
    ~StmtLease() {
        if (stmt_ == nullptr) {
            return;
        }
        if (cached_) {
            // Ends its read transaction and drops the bound values, also after an error.
            sqlite3_reset(stmt_);
            sqlite3_clear_bindings(stmt_);
        } else {
            sqlite3_finalize(stmt_);
        }
    }
    StmtLease(const StmtLease&) = delete;
    auto operator=(const StmtLease&) -> StmtLease& = delete;
    StmtLease(StmtLease&&) = delete;
    auto operator=(StmtLease&&) -> StmtLease& = delete;

    [[nodiscard]] auto get() const noexcept -> sqlite3_stmt* {
        return stmt_;
    }

private:
    sqlite3_stmt* stmt_;
    bool cached_;
};

// Whether sql holds no statement: only blanks, semicolons and comments.
[[nodiscard]] constexpr auto is_blank_sql(std::string_view sql) noexcept -> bool {
    while (!sql.empty()) {
        if (std::string_view(" \t\n\r\f;").contains(sql.front())) {
            sql.remove_prefix(1);
        } else if (sql.starts_with("--")) {
            sql.remove_prefix(std::min(sql.find('\n'), sql.size()));
        } else if (sql.starts_with("/*")) {
            const auto close = sql.find("*/", 2);
            if (close == std::string_view::npos) {
                return true; // SQLite ends an open comment at the end of the text
            }
            sql.remove_prefix(close + 2);
        } else {
            return false;
        }
    }
    return true;
}
static_assert(is_blank_sql("") && is_blank_sql(" ;\n-- x\n/* y */;") && is_blank_sql("/* open") && is_blank_sql("--"));
static_assert(!is_blank_sql("-- x\nselect 1") && !is_blank_sql("/*/ select 1 */ select 2") && !is_blank_sql("-"));

// SQLite reports some pragmas as writes even when they only read a setting, such as journal_mode.
[[nodiscard]] constexpr auto is_pragma(std::string_view sql) -> bool {
    constexpr std::string_view word = "pragma";
    const auto start = sql.find_first_not_of(" \t\n\r\f;");
    if (start == std::string_view::npos || sql.size() - start < word.size()) {
        return false;
    }
    for (std::size_t i = 0; i < word.size(); ++i) {
        const char c = sql[start + i];
        const char lc = (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
        if (lc != word[i]) {
            return false;
        }
    }
    return true;
}
static_assert(is_pragma("PRAGMA journal_mode") && is_pragma(" pragma x") && !is_pragma("delete") && !is_pragma("p"));

} // namespace detail

// Exact change stamp for a WAL-mode SQLite file: main DB + WAL stat metadata and the first 48 bytes
// of the WAL-index header in -shm (which every commit from any connection or process rewrites).
struct WalStamp {
    std::uint64_t db_ino = 0;
    std::int64_t db_size = 0;
    std::int64_t db_mtime_ns = 0;
    std::int64_t wal_size = -1;
    std::int64_t wal_mtime_ns = 0;
    std::array<std::uint8_t, 48> shm_hdr{};
    bool has_shm = false;
    bool valid = false;

    auto operator==(const WalStamp&) const -> bool = default;
};

namespace detail {
inline auto stat_mtime_ns(const struct stat& sb) noexcept -> std::int64_t {
#ifdef __APPLE__
    return (static_cast<std::int64_t>(sb.st_mtimespec.tv_sec) * 1'000'000'000LL) + sb.st_mtimespec.tv_nsec;
#else
    return (static_cast<std::int64_t>(sb.st_mtim.tv_sec) * 1'000'000'000LL) + sb.st_mtim.tv_nsec;
#endif
}

inline auto read_wal_stamp(const std::string& path, const std::string& wal_path, const std::string& shm_path) noexcept
    -> WalStamp {
    WalStamp st;
    if (path.empty() || path == ":memory:" || path.starts_with("file::memory:")) {
        return st;
    }
    struct stat sb{};
    if (::stat(path.c_str(), &sb) != 0) {
        return st;
    }
    st.db_ino = static_cast<std::uint64_t>(sb.st_ino);
    st.db_size = static_cast<std::int64_t>(sb.st_size);
    st.db_mtime_ns = stat_mtime_ns(sb);
    st.valid = true;

    if (::stat(wal_path.c_str(), &sb) == 0) {
        st.wal_size = static_cast<std::int64_t>(sb.st_size);
        st.wal_mtime_ns = stat_mtime_ns(sb);
    }
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): POSIX open
    const int fd = ::open(shm_path.c_str(), O_RDONLY);
    if (fd >= 0) {
        if (::pread(fd, st.shm_hdr.data(), st.shm_hdr.size(), 0) == static_cast<ssize_t>(st.shm_hdr.size())) {
            st.has_shm = true;
        }
        ::close(fd);
    }
    return st;
}
} // namespace detail

class Pool {
public:
    Pool(Pool&&) = delete;
    auto operator=(Pool&&) -> Pool& = delete;
    Pool(std::string_view path, int size) {
        if (size <= 0) {
            throw std::invalid_argument("db::sqlite: pool size must be positive");
        }
        all_.reserve(static_cast<size_t>(size));
        idle_.reserve(static_cast<size_t>(size));
        std::string path_str(path); // Convert to null-terminated string
        if (path_str.starts_with("env:")) {
            const char* value = std::getenv(path_str.substr(4).c_str());
            if (value == nullptr || *value == '\0') {
                throw std::runtime_error("db::sqlite: " + path_str.substr(4) + " is not set");
            }
            path_str = value;
        }
        path_ = path_str;
        wal_path_ = path_ + "-wal";
        shm_path_ = path_ + "-shm";
        // A throw below closes the connections opened so far (all_ owns them).
        for (int i = 0; i < size; ++i) {
            sqlite3* c = nullptr;
            // NOMUTEX: a pooled connection is used by one request at a time, so SQLite's per-call
            // connection mutex (stock THREADSAFE=1) is pure cost: a lock per sqlite3_column_* call.
            // Connections an app opens itself keep SQLite's default.
            // NOLINTNEXTLINE(*-signed-bitwise): SQLite's open flags are int
            constexpr int k_open_flags = SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_NOMUTEX;
            const int rc = sqlite3_open_v2(path_str.c_str(), &c, k_open_flags, nullptr);
            if (rc != SQLITE_OK) {
                const char* errmsg = c != nullptr ? sqlite3_errmsg(c) : "unknown";
                const std::string full_error =
                    std::format("db::sqlite: cannot open {} (errno={}, msg={})", path_str, rc, errmsg);
                if (c != nullptr) {
                    sqlite3_close(c);
                }
                throw std::runtime_error(full_error);
            }
            all_.push_back(std::make_unique<detail::Conn>());
            all_.back()->db = c;
            // Readers keep working during a write, a busy database waits rather than
            // failing at once, and foreign keys are enforced.
            sqlite3_busy_timeout(c, 5000);
            char* pragma_err = nullptr;
            const char* pragmas = (all_.size() == 1)
                                      ? "PRAGMA journal_mode=WAL; PRAGMA synchronous=NORMAL; PRAGMA foreign_keys=ON;"
                                      : "PRAGMA synchronous=NORMAL; PRAGMA foreign_keys=ON;";
            const int prc = sqlite3_exec(c, pragmas, nullptr, nullptr, &pragma_err);
            if (prc != SQLITE_OK) {
                const std::string msg = pragma_err != nullptr ? pragma_err : sqlite3_errmsg(c);
                if (pragma_err != nullptr) {
                    sqlite3_free(pragma_err);
                }
                throw std::runtime_error("db::sqlite: pragma failed: " + msg);
            }
            if (const std::int64_t bytes = mmap_size(); bytes > 0) {
                // Best effort: a build or engine without memory mapping ignores or refuses it.
                (void)sqlite3_exec(c, std::format("PRAGMA mmap_size={};", bytes).c_str(), nullptr, nullptr, nullptr);
            }
            for (const auto& hook : connection_hooks()) {
                hook(c);
            }
        }
        for (const auto& conn : all_) {
            idle_.push_back(conn.get());
        }
        // Which SQLite this process runs on, once: a build that silently linked another library
        // (as macOS's own used to be) shows up in the first lines of the log.
        static std::once_flag logged;
        std::call_once(logged, [] -> void {
            std::string_view origin = engine();
            if (!bundled_version().empty()) {
                origin = "bundled";
            } else if (origin == "sqlite") {
                origin = "system library";
            }
            web::log::info("SQLite {} ({})", engine_version(), origin);
        });
    }
    ~Pool() = default;
    Pool(const Pool&) = delete;
    auto operator=(const Pool&) -> Pool& = delete;

    [[nodiscard]] auto path() const noexcept -> const std::string& {
        return path_;
    }
    [[nodiscard]] auto stamp() const noexcept -> WalStamp {
        return detail::read_wal_stamp(path_, wal_path_, shm_path_);
    }

    // Request-reentrant acquire: if the current request already holds a connection from this
    // pool, reuse it instead of blocking on a second slot (prevents pool self-deadlocks when
    // helper functions acquire a handle while the caller still holds one). Leases live in the
    // Pool (not thread_local) so Handles destroyed on another thread after coroutine resume
    // release cleanly without leaking or dangling.
    auto acquire() -> sqlite3* {
        return acquire_conn()->take_raw();
    }
    // As acquire(), with the connection's statement cache; release with release(conn->db).
    auto acquire_conn() -> detail::Conn* {
        const auto owner = web::detail::lease_owner();
        std::unique_lock lock(mu_);
        for (auto& lease : active_) {
            if (lease.owner == owner) {
                ++lease.depth;
                return lease.conn;
            }
        }
        cv_.wait(lock, [&] -> bool { return !idle_.empty(); });
        auto* const c = idle_.back();
        idle_.pop_back();
        active_.push_back({.conn = c, .owner = owner, .depth = 1});
        return c;
    }
    // One more lease on a connection the caller has leased already.
    void retain(const detail::Conn* conn) {
        const std::scoped_lock lock(mu_);
        const auto lease = std::find_if(active_.begin(), active_.end(),
                                        [conn](const ActiveLease& l) -> bool { return l.conn == conn; });
        if (lease == active_.end()) {
            throw std::logic_error("db::sqlite: the connection is not leased");
        }
        ++lease->depth;
    }
    void release(sqlite3* c) {
        detail::Conn* conn = nullptr;
        {
            const std::scoped_lock lock(mu_);
            const auto lease = std::find_if(active_.begin(), active_.end(),
                                            [c](const ActiveLease& l) -> bool { return l.conn->db == c; });
            if (lease != active_.end()) {
                if (--lease->depth > 0) {
                    return;
                }
                conn = lease->conn;
                *lease = active_.back();
                active_.pop_back();
            }
        }
        if (conn == nullptr) {
            // Not in active_ (e.g. raw connection): still one of ours, so it goes back.
            const auto it = std::find_if(all_.begin(), all_.end(),
                                         [c](const auto& owned) -> bool { return owned->db == c; });
            if (it == all_.end()) {
                return;
            }
            conn = it->get();
        }
        if (sqlite3_get_autocommit(c) == 0) {
            (void)sqlite3_exec(c, "ROLLBACK", nullptr, nullptr, nullptr);
        }
        conn->raw_taken = false;
        {
            const std::scoped_lock lock(mu_);
            idle_.push_back(conn);
        }
        cv_.notify_one();
    }
    void acquire_write() {
        const auto owner = web::detail::lease_owner();
        std::unique_lock lock(write_mu_);
        write_cv_.wait(lock, [&] -> bool { return write_depth_ == 0 || write_owner_ == owner; });
        write_owner_ = owner;
        ++write_depth_;
    }
    void release_write() noexcept {
        bool woke = false;
        {
            const std::scoped_lock lock(write_mu_);
            if (write_depth_ > 0 && --write_depth_ == 0) {
                write_owner_ = 0;
                woke = true;
            }
        }
        if (woke) {
            write_cv_.notify_one();
        }
    }

private:
    struct ActiveLease {
        detail::Conn* conn = nullptr;
        web::detail::LeaseOwner owner{};
        int depth = 0;
    };

    std::string path_;
    std::string wal_path_;
    std::string shm_path_;
    std::vector<std::unique_ptr<detail::Conn>> all_; // every connection, for its lifetime
    std::vector<detail::Conn*> idle_;                // those not leased
    std::vector<ActiveLease> active_;                // currently leased connections (bounded by all_.size())
    std::mutex mu_;
    std::condition_variable cv_;
    std::mutex write_mu_;
    std::condition_variable write_cv_;
    web::detail::LeaseOwner write_owner_{}; // 0 means no holder
    int write_depth_ = 0;
};

// ── Handle<Intent> ────────────────────────────────────────────────────────────

// One result row, read in place by the function given to query_map. It is valid only during
// that call. text(i) is what query() would have put in the row; integer(i) and real(i) give the
// stored value when reading it is the same as parsing that text, so nothing is rendered or parsed.
class Columns {
public:
    Columns(sqlite3_stmt* stmt, int count) : stmt_(stmt), count_(count) {}

    [[nodiscard]] auto size() const -> size_t {
        return static_cast<size_t>(count_);
    }
    // "" for NULL and for a column the row does not have.
    [[nodiscard]] auto text(size_t i) const -> std::string_view {
        if (!in_row(i)) {
            return {};
        }
        const int col = static_cast<int>(i);
        const auto* txt = web::c_api::c_str(sqlite3_column_text(stmt_, col));
        if (txt == nullptr) {
            return {};
        }
        const int len = sqlite3_column_bytes(stmt_, col);
        return {txt, len > 0 ? static_cast<size_t>(len) : 0U};
    }
    // Whether text(i) is empty. A stored number never is, and is not rendered to find out.
    [[nodiscard]] auto empty(size_t i) const -> bool {
        const int type = type_of(i);
        return type == SQLITE_NULL || ((type == SQLITE_TEXT || type == SQLITE_BLOB) && text(i).empty());
    }
    [[nodiscard]] auto integer(size_t i) const -> std::optional<std::int64_t> {
        if (type_of(i) != SQLITE_INTEGER) {
            return std::nullopt;
        }
        return sqlite3_column_int64(stmt_, static_cast<int>(i));
    }
    [[nodiscard]] auto real(size_t i) const -> std::optional<double> {
        if (type_of(i) != SQLITE_FLOAT) {
            return std::nullopt;
        }
        const double v = sqlite3_column_double(stmt_, static_cast<int>(i));
        return db::detail::reads_back_from_15_digits(v) ? std::optional<double>(v) : std::nullopt;
    }

private:
    [[nodiscard]] auto in_row(size_t i) const -> bool {
        return std::cmp_less(i, count_);
    }
    [[nodiscard]] auto type_of(size_t i) const -> int {
        return in_row(i) ? sqlite3_column_type(stmt_, static_cast<int>(i)) : SQLITE_NULL;
    }

    sqlite3_stmt* stmt_;
    int count_;
};

template<typename Intent = Read>
class Handle {
public:
    Handle(Handle&&) = delete;
    auto operator=(Handle&&) -> Handle& = delete;
    explicit Handle(Pool& pool) : pool_(pool) {
        acquire_resources();
    }
    explicit Handle(std::shared_ptr<Pool> pool) : owned_pool_(std::move(pool)), pool_(require_pool(owned_pool_)) {
        acquire_resources();
    }
    // NOLINTNEXTLINE(bugprone-exception-escape): release() only push_backs into capacity reserved for every connection
    ~Handle() {
        write_lock_.reset();
        if (conn_ != nullptr) {
            if constexpr (std::is_same_v<Intent, Write>) {
                --lease_->writers;
            }
            pool_.release(conn_);
        }
    }
    Handle(const Handle&) = delete;
    auto operator=(const Handle&) -> Handle& = delete;

    [[nodiscard]] auto pool() const noexcept -> const Pool& {
        return pool_;
    }
    [[nodiscard]] auto in_transaction() const noexcept -> bool {
        return conn_ != nullptr && sqlite3_get_autocommit(conn_) == 0;
    }

    // Runs fn with its reads in one read transaction, and returns what fn returns:
    //   const auto page = h.read_tx([&] { return Page{.user = find_user(h, id), .posts = posts_of(h, id)}; });
    // SQLite then takes and drops its shared lock once rather than once per statement, and the
    // reads see one snapshot. For a run of quick reads: an open snapshot stops the write-ahead log
    // from being reused, so fn cannot be a coroutine and must not wait. A write handle or the raw
    // connection may write, so opening or taking one inside fn ends the transaction, and with one
    // already open or taken there is none: the reads then run on their own, as they do without this.
    template<typename Fn>
    auto read_tx(Fn&& fn) const -> std::invoke_result_t<Fn>
        requires std::is_same_v<Intent, Read> && (!detail::Awaitable<std::remove_cvref_t<std::invoke_result_t<Fn>>>)
    {
        // Its own lease, so the connection stays this request's even if fn drops the last handle.
        struct Lease {
            std::shared_ptr<Pool> owned;
            Pool& pool;
            detail::Conn* conn;
            bool began = false;
            Lease(std::shared_ptr<Pool> o, Pool& p, detail::Conn* c) : owned(std::move(o)), pool(p), conn(c) {
                pool.retain(conn);
            }
            // NOLINTNEXTLINE(bugprone-exception-escape): as ~Handle
            ~Lease() {
                if (began) {
                    conn->end_read();
                }
                pool.release(conn->db);
            }
            Lease(const Lease&) = delete;
            auto operator=(const Lease&) -> Lease& = delete;
            Lease(Lease&&) = delete;
            auto operator=(Lease&&) -> Lease& = delete;
        };
        Lease lease(owned_pool_, pool_, lease_);
        lease.began = lease.conn->begin_read();
        return std::invoke(std::forward<Fn>(fn));
    }

    // Read — always available
    auto query(std::string_view sql) -> Result {
        return const_cast<const Handle*>(this)->query(sql);
    }
    [[nodiscard]] auto query(std::string_view sql) const -> Result {
        // One statement runs prepared and cached; a script needs sqlite3_exec to run all of it.
        if (single_statement(sql)) {
            return run<Row>(ErrorText::plain, sql);
        }
        return run_script(sql);
    }

    template<typename... Args>
    auto query(std::string_view sql, Args&&... args) -> Result {
        return const_cast<const Handle*>(this)->query(sql, std::forward<Args>(args)...);
    }
    template<typename... Args>
    [[nodiscard]] auto query(std::string_view sql, Args&&... args) const -> Result {
        return run<Row>(ErrorText::with_sql, sql, std::forward<Args>(args)...);
    }

    // As query, but a NULL column is std::nullopt rather than an empty string.
    template<typename... Args>
    [[nodiscard]] auto query_nullable(std::string_view sql, Args&&... args) const -> NullableResult {
        return run<NullableRow>(ErrorText::with_sql, sql, std::forward<Args>(args)...);
    }

    // Typed results. NULL needs std::optional<T>; a bad value throws.
    //   for (auto [id, total] : h.query_as<std::string, double>("select id, sum(x) from t group by id")) ...
    //   auto n = h.scalar<int64_t>("select count(*) from t").value_or(0);
    // NOLINTBEGIN(modernize-use-nodiscard): also called for a statement's effect, result unused
    template<typename... Cols, typename... Args>
    auto query_as(std::string_view sql, Args&&... args) const -> std::vector<std::tuple<Cols...>> {
        std::vector<std::tuple<Cols...>> rows;
        run_typed<Cols...>(
            sql, [&](sqlite3_stmt* stmt) -> void { rows.push_back(typed_row<Cols...>(stmt)); },
            std::forward<Args>(args)...);
        return rows;
    }
    // First column of the first row; nullopt if there are no rows or it is NULL.
    template<typename T, typename... Args>
    auto scalar(std::string_view sql, Args&&... args) const -> std::optional<T> {
        std::optional<T> first;
        bool seen = false;
        run_typed<T>(
            sql,
            [&](sqlite3_stmt* stmt) -> void {
                // Later rows are stepped through, as before, so a failure in them still throws.
                if (!std::exchange(seen, true) && sqlite3_column_type(stmt, 0) != SQLITE_NULL) {
                    first = column_as<T>(stmt, 0);
                }
            },
            std::forward<Args>(args)...);
        return first;
    }
    // Each row is handed to fn as a Columns, and what fn returns is collected: rows become
    // values without a text copy of every cell in between.
    //   auto names = h.query_map("select name from t", [](const auto& c) { return std::string(c.text(0)); });
    template<typename Fn, typename... Args>
    auto query_map(std::string_view sql, Fn fn, Args&&... args) const
        -> std::vector<std::invoke_result_t<Fn&, const Columns&>> {
        std::vector<std::invoke_result_t<Fn&, const Columns&>> out;
        run_typed<>(
            sql,
            [&](sqlite3_stmt* stmt) -> void {
                const Columns row(stmt, sqlite3_column_count(stmt));
                out.push_back(std::invoke(fn, row));
            },
            std::forward<Args>(args)...);
        return out;
    }
    // NOLINTEND(modernize-use-nodiscard)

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

    // Convert borrowed string views / raw C strings into owning values before crossing onto an I/O thread.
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
    // NOLINTBEGIN(cppcoreguidelines-missing-std-forward): args are forwarded into the captured tuple
    template<typename... Args>
    auto async_query(std::string_view sql, Args&&... args) const {
        return web::run_on_io(
            [this, s = std::string(sql), t = std::make_tuple(own_async_arg(std::forward<Args>(args))...)] -> auto {
                return std::apply([&](const auto&... a) -> auto { return query(s, a...); }, t);
            });
    }

    template<typename... Args>
    auto async_query_nullable(std::string_view sql, Args&&... args) const {
        return web::run_on_io(
            [this, s = std::string(sql), t = std::make_tuple(own_async_arg(std::forward<Args>(args))...)] -> auto {
                return std::apply([&](const auto&... a) -> auto { return query_nullable(s, a...); }, t);
            });
    }

    template<typename... Cols, typename... Args>
    [[nodiscard]] auto async_query_as(std::string_view sql, Args&&... args) const {
        return web::run_on_io(
            [this, s = std::string(sql), t = std::make_tuple(own_async_arg(std::forward<Args>(args))...)] -> auto {
                return std::apply([&](const auto&... a) -> auto { return query_as<Cols...>(s, a...); }, t);
            });
    }

    template<typename Fn, typename... Args>
    [[nodiscard]] auto async_query_map(std::string_view sql, Fn fn, Args&&... args) const {
        return web::run_on_io([this, s = std::string(sql), f = std::move(fn),
                               t = std::make_tuple(own_async_arg(std::forward<Args>(args))...)] -> auto {
            return std::apply([&](const auto&... a) -> auto { return query_map(s, f, a...); }, t);
        });
    }

    template<typename T, typename... Args>
    [[nodiscard]] auto async_scalar(std::string_view sql, Args&&... args) const {
        return web::run_on_io(
            [this, s = std::string(sql), t = std::make_tuple(own_async_arg(std::forward<Args>(args))...)] -> auto {
                return std::apply([&](const auto&... a) -> auto { return scalar<T>(s, a...); }, t);
            });
    }

    template<typename... Args>
    auto async_exec(std::string_view sql, Args&&... args)
        requires std::is_same_v<Intent, Write>
    {
        return web::run_on_io(
            [this, s = std::string(sql), t = std::make_tuple(own_async_arg(std::forward<Args>(args))...)] -> auto {
                std::apply([&](const auto&... a) -> auto { exec(s, a...); }, t);
            });
    }
    // NOLINTEND(cppcoreguidelines-missing-std-forward)

    // For a loadable extension or a custom function on this connection.
    [[nodiscard]] auto native() const -> sqlite3* {
        return lease_->take_raw();
    }

private:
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

    // with_sql names the step and the SQL in an error; plain gives SQLite's message alone,
    // which is what a statement without parameters has always thrown.
    enum class ErrorText : std::uint8_t { with_sql, plain };
    // Tells SQLite the statement will be kept, so it is not carved from short-lived memory.
    static constexpr unsigned k_persistent = SQLITE_PREPARE_PERSISTENT;

    // The whole of sql through sqlite3_exec: every statement of a script, rows as text.
    [[nodiscard]] auto run_script(std::string_view sql) const -> Result {
        const web::TimingSpan timing("sql");
        struct ExecState {
            Result result;
            std::exception_ptr ex;
        };
        if constexpr (!std::is_same_v<Intent, Write>) {
            return run_read_script(sql);
        }
        const detail::SchemaWatch watch(true); // a script may hold anything
        ExecState state;
        char* err = nullptr;
        // string_view does not guarantee a terminating NUL.
        const std::string text(sql);
        const int rc = sqlite3_exec(
            conn_, text.c_str(),
            [](void* data, int cols, char** vals, char**) -> int {
                auto& st = *static_cast<ExecState*>(data);
                try {
                    Row row;
                    row.reserve(static_cast<size_t>(cols));
                    for (int i = 0; i < cols; ++i) {
                        row.emplace_back(vals[i] != nullptr ? vals[i] : "");
                    }
                    st.result.push_back(std::move(row));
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

    // A script on a read handle: each statement is prepared and checked before it runs.
    [[nodiscard]] auto run_read_script(std::string_view sql) const -> Result {
        if (sql.size() > static_cast<size_t>(std::numeric_limits<int>::max())) {
            throw std::length_error("db::sqlite: SQL statement too large");
        }
        const detail::SchemaWatch watch(true);
        Result rows;
        while (!detail::is_blank_sql(sql)) {
            sqlite3_stmt* raw = nullptr;
            const char* tail = nullptr;
            if (sqlite3_prepare_v3(conn_, sql.data(), static_cast<int>(sql.size()), 0U, &raw, &tail) != SQLITE_OK) {
                throw std::runtime_error(sqlite3_errmsg(conn_));
            }
            const detail::StmtLease stmt(raw, false);
            if (raw == nullptr) {
                break; // SQLite stops at a NUL byte, as sqlite3_exec does
            }
            require_allowed(raw, sql);
            auto part = step_rows<Row>(raw, ErrorText::plain, sql);
            rows.insert(rows.end(), std::make_move_iterator(part.begin()), std::make_move_iterator(part.end()));
            sql = rest_of(sql, tail);
        }
        return rows;
    }

    // What sqlite3_prepare left unread; tail points into sql.
    [[nodiscard]] static auto rest_of(std::string_view sql, const char* tail) -> std::string_view {
        return tail == nullptr ? std::string_view{} : sql.substr(static_cast<size_t>(tail - sql.data()));
    }

    // A read handle holds no write lock, so a write through it would race the pool's writer.
    static void require_allowed(sqlite3_stmt* stmt, std::string_view sql) {
        if constexpr (!std::is_same_v<Intent, Write>) {
            if (stmt != nullptr && sqlite3_stmt_readonly(stmt) == 0 && !detail::is_pragma(sql)) {
                throw std::logic_error("db::sqlite: a write needs Handle<Write> (SQL: " + std::string(sql) + ")");
            }
        }
    }

    // Whether sql is exactly one statement, so the prepared path runs all of it. The answer
    // is cached with the statement. Anything that does not prepare counts as a script, and
    // sqlite3_exec then reports the error as it always has.
    [[nodiscard]] auto single_statement(std::string_view sql) const -> bool {
        auto& stmts = lease_->stmts;
        if (!stmts.enabled()) {
            return false;
        }
        stmts.sync();
        if (const auto* entry = stmts.find(sql)) {
            return !entry->script;
        }
        if (sql.size() > static_cast<size_t>(std::numeric_limits<int>::max())) {
            return false;
        }
        sqlite3_stmt* raw = nullptr;
        const char* tail = nullptr;
        const int rc = sqlite3_prepare_v3(conn_, sql.data(), static_cast<int>(sql.size()), k_persistent, &raw, &tail);
        const bool rest_is_blank = detail::is_blank_sql(rest_of(sql, tail));
        if (rc != SQLITE_OK || raw == nullptr || !rest_is_blank) {
            sqlite3_finalize(raw);
            if (rc == SQLITE_OK) {
                (void)stmts.put(sql, nullptr, true);
            }
            return false;
        }
        if (!stmts.put(sql, raw, false)) {
            sqlite3_finalize(raw);
        }
        return true;
    }

    // The statement for sql: the connection's cached one, or a fresh one when the cache is
    // off or the cached one is mid-run (a query issued from inside a row callback).
    [[nodiscard]] auto statement(std::string_view sql, ErrorText errors) const -> std::pair<sqlite3_stmt*, bool> {
        auto& stmts = lease_->stmts;
        stmts.sync();
        const auto* entry = stmts.enabled() ? stmts.find(sql) : nullptr;
        if (entry != nullptr && entry->stmt != nullptr && sqlite3_stmt_busy(entry->stmt) == 0) {
            return {entry->stmt, true};
        }
        const bool keep = stmts.enabled() && entry == nullptr;
        if (sql.size() > static_cast<size_t>(std::numeric_limits<int>::max())) {
            throw std::length_error("db::sqlite: SQL statement too large");
        }
        sqlite3_stmt* raw = nullptr;
        const char* tail = nullptr;
        // Passing the length: string_view does not guarantee a terminating NUL.
        if (sqlite3_prepare_v3(conn_, sql.data(), static_cast<int>(sql.size()), keep ? k_persistent : 0U, &raw,
                               &tail) != SQLITE_OK) {
            const std::string err = sqlite3_errmsg(conn_);
            throw std::runtime_error(errors == ErrorText::plain
                                         ? err
                                         : "db::sqlite: prepare failed: " + err + " (SQL: " + std::string(sql) + ")");
        }
        if (!detail::is_blank_sql(rest_of(sql, tail))) {
            // Only the first statement would run. Arguments and typed results belong to one statement.
            sqlite3_finalize(raw);
            throw std::runtime_error("db::sqlite: more than one statement (SQL: " + std::string(sql) + ")");
        }
        // Not kept when every cached statement is mid-run: this one is then finalized after use.
        const bool kept = keep && raw != nullptr && stmts.put(sql, raw, false);
        return {raw, kept};
    }

    // Column i as T. A column stored as the type asked for is read as is; anything else goes
    // through its text and db::detail::convert, which decides what converts and what throws.
    template<typename T>
    [[nodiscard]] static auto column_as(sqlite3_stmt* stmt, int i) -> T {
        const int type = sqlite3_column_type(stmt, i);
        if constexpr (db::detail::is_optional<T>::value) {
            if (type == SQLITE_NULL) {
                return std::nullopt;
            }
            return column_as<typename T::value_type>(stmt, i);
        } else {
            if constexpr (std::is_same_v<T, bool>) {
                if (type == SQLITE_INTEGER) {
                    return sqlite3_column_int64(stmt, i) != 0;
                }
            } else if constexpr (std::is_integral_v<T>) {
                if (type == SQLITE_INTEGER) {
                    const sqlite3_int64 v = sqlite3_column_int64(stmt, i);
                    if (std::in_range<T>(v)) {
                        return static_cast<T>(v);
                    }
                }
            } else if constexpr (std::is_same_v<T, double>) {
                if (type == SQLITE_FLOAT) {
                    const double v = sqlite3_column_double(stmt, i);
                    if (db::detail::reads_back_from_15_digits(v)) {
                        return v;
                    }
                }
            }
            if (type == SQLITE_NULL) {
                return db::detail::convert<T>(std::nullopt, static_cast<size_t>(i));
            }
            const auto* txt = web::c_api::c_str(sqlite3_column_text(stmt, i));
            if (txt == nullptr) {
                if (sqlite3_errcode(sqlite3_db_handle(stmt)) == SQLITE_NOMEM) {
                    throw std::bad_alloc();
                }
                return db::detail::convert<T>(std::nullopt, static_cast<size_t>(i));
            }
            const int len = sqlite3_column_bytes(stmt, i);
            const std::string_view sv(txt, len > 0 ? static_cast<size_t>(len) : 0U);
            if constexpr (std::is_same_v<T, std::string>) {
                return std::string(sv);
            }
            return db::detail::convert_sv<T>(sv, static_cast<size_t>(i));
        }
    }

    template<typename... Cols>
    [[nodiscard]] static auto typed_row(sqlite3_stmt* stmt) -> std::tuple<Cols...> {
        int i = 0; // NOLINT(misc-const-correctness): incremented by the pack expansion
        // Braces evaluate left to right, so each column is read once, in order.
        return std::tuple<Cols...>{column_as<Cols>(stmt, i++)...};
    }

    // Steps sql and hands each row's statement to on_row, for reading columns in place.
    template<typename... Cols, typename OnRow, typename... Args>
    void run_typed(std::string_view sql, const OnRow& on_row, Args&&... args) const {
        const web::TimingSpan timing("sql");
        const detail::SchemaWatch watch(!detail::keeps_schema(sql)); // outlives the statement's run
        const auto [raw_stmt, cached] = statement(sql, ErrorText::with_sql);
        const detail::StmtLease stmt(raw_stmt, cached);
        require_allowed(stmt.get(), sql);
        bind_all(stmt.get(), sql, std::forward<Args>(args)...);
        int rc = SQLITE_OK;
        while ((rc = sqlite3_step(stmt.get())) == SQLITE_ROW) {
            // Counted after the step: a reused statement is re-prepared there if the schema changed.
            const int cols = sqlite3_column_count(stmt.get());
            if (std::cmp_less(cols, sizeof...(Cols))) {
                throw std::runtime_error(
                    std::format("db: query returned {} columns, expected {}", cols, sizeof...(Cols)));
            }
            on_row(stmt.get());
        }
        if (rc != SQLITE_DONE) {
            // Snapshot errmsg before the statement is reset or finalized.
            const std::string err = sqlite3_errmsg(conn_);
            throw std::runtime_error("db::sqlite: step failed: " + err + " (SQL: " + std::string(sql) + ")");
        }
    }

    template<typename RowT, typename... Args>
    [[nodiscard]] auto run(ErrorText errors, std::string_view sql, Args&&... args) const -> std::vector<RowT> {
        const web::TimingSpan timing("sql");
        const detail::SchemaWatch watch(!detail::keeps_schema(sql)); // outlives the statement's run
        const auto [raw_stmt, cached] = statement(sql, errors);
        const detail::StmtLease stmt(raw_stmt, cached);
        require_allowed(stmt.get(), sql);
        bind_all(stmt.get(), sql, std::forward<Args>(args)...);
        return step_rows<RowT>(stmt.get(), errors, sql);
    }

    // Steps stmt to its end and collects the rows.
    template<typename RowT>
    [[nodiscard]] auto step_rows(sqlite3_stmt* stmt, ErrorText errors, std::string_view sql) const
        -> std::vector<RowT> {
        std::vector<RowT> result;
        int rc = SQLITE_OK;
        while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
            // Counted after the step: a reused statement is re-prepared there if the schema changed.
            const int cols = sqlite3_column_count(stmt);
            RowT row;
            row.reserve(static_cast<size_t>(cols));
            for (int i = 0; i < cols; ++i) {
                const int type = sqlite3_column_type(stmt, i);
                if (type == SQLITE_NULL) {
                    if constexpr (std::is_same_v<RowT, NullableRow>) {
                        row.emplace_back(std::nullopt);
                    } else {
                        row.emplace_back();
                    }
                    continue;
                }
                const auto* txt = web::c_api::c_str(sqlite3_column_text(stmt, i));
                if (txt == nullptr && sqlite3_errcode(conn_) == SQLITE_NOMEM) {
                    throw std::bad_alloc();
                }
                const int len = sqlite3_column_bytes(stmt, i);
                const std::string_view sv =
                    (txt != nullptr && len > 0) ? std::string_view(txt, static_cast<size_t>(len)) : std::string_view();
                if constexpr (std::is_same_v<RowT, NullableRow>) {
                    row.emplace_back(std::string(sv));
                } else {
                    row.emplace_back(sv);
                }
            }
            result.push_back(std::move(row));
        }
        if (rc != SQLITE_DONE) {
            // Snapshot errmsg before the statement is reset or finalized.
            const std::string err = sqlite3_errmsg(conn_);
            throw std::runtime_error(errors == ErrorText::plain
                                         ? err
                                         : "db::sqlite: step failed: " + err + " (SQL: " + std::string(sql) + ")");
        }
        return result;
    }

    void acquire_resources() {
        // Acquire connection BEFORE write_lock_ so a Handle<Write> never holds write_lock_ while
        // waiting for a pool slot held by a Handle<Read> upgrading to Write (prevents AB-BA deadlock).
        lease_ = pool_.acquire_conn();
        conn_ = lease_->db;
        if constexpr (std::is_same_v<Intent, Write>) {
            lease_->end_read(); // before waiting for the lock, and so that no write joins it
            ++lease_->writers;
            try {
                write_lock_.emplace(pool_);
            } catch (...) {
                --lease_->writers;
                pool_.release(conn_);
                conn_ = nullptr;
                throw;
            }
        }
    }

    static auto require_pool(const std::shared_ptr<Pool>& pool) -> Pool& {
        if (!pool) {
            throw std::invalid_argument("db::sqlite: null pool");
        }
        return *pool;
    }

    // Declared before pool_/write_lock_/lease_/conn_ so ~Handle and write_lock_ release
    // while the Pool is still kept alive by owned_pool_.
    std::shared_ptr<Pool> owned_pool_;
    Pool& pool_;
    std::optional<WriteGuard> write_lock_;
    detail::Conn* lease_ = nullptr;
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
    // Straight to SQLite: VACUUM INTO writes only the new file, so a read handle may run it too.
    // NOLINTBEGIN(cppcoreguidelines-pro-type-vararg): sqlite3_mprintf quotes the path
    const std::unique_ptr<char, decltype(&sqlite3_free)> vacuum(
        sqlite3_mprintf("VACUUM INTO %Q", tmp_file.string().c_str()), &sqlite3_free);
    // NOLINTEND(cppcoreguidelines-pro-type-vararg)
    if (vacuum == nullptr) {
        throw std::bad_alloc();
    }
    if (sqlite3_exec(h.native(), vacuum.get(), nullptr, nullptr, nullptr) != SQLITE_OK) {
        throw std::runtime_error(std::string("db::sqlite: backup failed: ") + sqlite3_errmsg(h.native()));
    }
    fs::permissions(tmp_file, fs::perms::owner_read | fs::perms::owner_write, fs::perm_options::replace);
    fs::rename(tmp_file, file);
    std::vector<fs::path> kept;
    const std::string pfx = o.prefix + "-";
    for (const fs::directory_entry& e : fs::directory_iterator(o.dir)) {
        if (e.path().extension() == ".db" && e.path().filename().string().starts_with(pfx)) {
            kept.push_back(e.path());
        }
    }
    std::sort(kept.begin(), kept.end()); // stamps sort by time
    if (o.keep > 0 && kept.size() > o.keep) {
        const auto stale = kept.size() - o.keep;
        for (std::size_t i = 0; i < stale; ++i) {
            std::error_code ec;
            fs::remove(kept[i], ec);
        }
    }
    return file;
}

// Bounded, thread-safe, WAL-stamped cache bound to a SQLite database file.
// Entries are invalidated automatically whenever any connection or process commits to the database.
// Never serves or populates cached entries when called on a handle inside an open transaction.
template<typename Key, typename Value>
class WalCache {
public:
    explicit WalCache(std::size_t max_entries = 32) : max_entries_(std::max<std::size_t>(1, max_entries)) {}

    template<typename HandleT, typename Fn>
    auto get_or_compute(const HandleT& h, const Key& key, Fn&& fn) -> Value {
        if (h.in_transaction()) {
            return std::forward<Fn>(fn)();
        }
        const WalStamp st = h.pool().stamp();
        if (!st.valid) {
            return std::forward<Fn>(fn)();
        }
        {
            const std::scoped_lock lk(mu_);
            for (auto it = entries_.begin(); it != entries_.end(); ++it) {
                if (it->key == key && it->stamp == st) {
                    Value hit = it->value;
                    if (std::next(it) != entries_.end()) {
                        auto e = std::move(*it);
                        entries_.erase(it);
                        entries_.push_back(std::move(e));
                    }
                    return hit;
                }
            }
        }
        Value computed = std::forward<Fn>(fn)();
        const WalStamp post_st = h.pool().stamp();
        if (post_st.valid) {
            const std::scoped_lock lk(mu_);
            for (auto it = entries_.begin(); it != entries_.end(); ++it) {
                if (it->key == key) {
                    entries_.erase(it);
                    break;
                }
            }
            if (entries_.size() >= max_entries_) {
                entries_.erase(entries_.begin());
            }
            entries_.push_back(Entry{.stamp = post_st, .key = key, .value = computed});
        }
        return computed;
    }

    void clear() {
        const std::scoped_lock lk(mu_);
        entries_.clear();
    }

    [[nodiscard]] auto size() const -> std::size_t {
        const std::scoped_lock lk(mu_);
        return entries_.size();
    }

private:
    struct Entry {
        WalStamp stamp;
        Key key;
        Value value;
    };

    std::size_t max_entries_;
    mutable std::mutex mu_;
    std::vector<Entry> entries_;
};

} // namespace db::sqlite
#endif // REVET_DB_SQLITE

#endif
