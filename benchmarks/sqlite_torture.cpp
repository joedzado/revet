// Torture test for the engine linked behind db::sqlite (sqlite, libsql or turso).
//
// A bank of accounts and a ledger of transfers, driven through db::sqlite only:
//   1. load:   threads mix point reads, full-table sums, ledger scans, transfers and
//              deliberately abandoned transfers for a fixed time;
//   2. checks: the total balance never moves, every balance equals its ledger history,
//              the engine's own integrity check passes, and all of it holds after reopening;
//   3. crash:  a child process writes flat out and is killed (SIGKILL) mid-transaction,
//              then the database is reopened and checked again.
//
// The last line is `RESULT key=value ...`, for comparing engines (scripts/sqlite_ab.sh).
// Exit status is 1 when a check fails.
#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <format>
#include <memory>
#include <optional>
#include <print>
#include <revet/db/sqlite.hpp>
#include <string>
#include <string_view>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;
constexpr std::int64_t k_start_balance = 1000;

struct Options {
    int seconds = 10;
    int threads = 8;
    int accounts = 1000;
    int write_pct = 20;
    int crash_rounds = 5;
    int stmt_cache = -1; // statements kept per connection; -1 leaves db::sqlite's default
    int mmap_mb = -1;    // MiB of the file mapped for reads; -1 leaves db::sqlite's default
    std::string path;
    bool crash_child = false;
};

struct Rng {
    std::uint64_t s;
    auto next() -> std::uint64_t {
        s ^= s << 13U;
        s ^= s >> 7U;
        s ^= s << 17U;
        return s;
    }
    // Uniform enough for load generation: [0, n).
    auto below(std::uint64_t n) -> std::int64_t {
        return static_cast<std::int64_t>(next() % n);
    }
};

struct Tally {
    std::uint64_t reads = 0;
    std::uint64_t writes = 0;
    std::uint64_t rollbacks = 0;
    std::uint64_t errors = 0;
    std::uint64_t sum_violations = 0; // a reader saw a total other than accounts * start balance
    std::vector<std::uint32_t> read_ns;
    std::vector<std::uint32_t> write_ns;
    std::string first_error;
};

auto elapsed_ns(Clock::time_point t0) -> std::uint32_t {
    const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - t0).count();
    return static_cast<std::uint32_t>(std::min<std::int64_t>(ns, UINT32_MAX));
}

// Moves money between two accounts and records it; one in sixteen is abandoned before commit.
auto transfer(db::sqlite::Pool& pool, const Options& o, Rng& rng, Tally& t) -> void {
    const std::int64_t from = 1 + rng.below(static_cast<std::uint64_t>(o.accounts));
    std::int64_t to = 1 + rng.below(static_cast<std::uint64_t>(o.accounts));
    if (to == from) {
        to = (from % o.accounts) + 1;
    }
    const std::int64_t amount = 1 + rng.below(50);
    const bool abandon = rng.below(16) == 0;

    db::sqlite::Handle<db::Write> h(pool);
    db::sqlite::Transaction tx(h);
    if (!h.scalar<std::int64_t>("select balance from accounts where id = ?", from)) {
        throw std::runtime_error("account " + std::to_string(from) + " is missing");
    }
    h.exec("update accounts set balance = balance - ? where id = ?", amount, from);
    h.exec("update accounts set balance = balance + ? where id = ?", amount, to);
    h.exec("insert into ledger (src, dst, amount, note) values (?, ?, ?, ?)", from, to, amount,
           std::format("transfer {} -> {}", from, to));
    if (abandon) {
        ++t.rollbacks; // tx rolls back on scope exit
        return;
    }
    tx.commit();
    ++t.writes;
}

auto read(db::sqlite::Pool& pool, const Options& o, Rng& rng, Tally& t) -> void {
    const db::sqlite::Handle<db::Read> h(pool);
    const std::int64_t kind = rng.below(100);
    if (kind < 70) {
        const std::int64_t id = 1 + rng.below(static_cast<std::uint64_t>(o.accounts));
        if (!h.scalar<std::int64_t>("select balance from accounts where id = ?", id)) {
            throw std::runtime_error("account " + std::to_string(id) + " is missing");
        }
    } else if (kind < 90) {
        // Transfers are atomic, so no reader may ever see money in flight.
        const auto total = h.scalar<std::int64_t>("select sum(balance) from accounts").value_or(-1);
        if (total != o.accounts * k_start_balance) {
            ++t.sum_violations;
        }
    } else {
        (void)h.query_as<std::int64_t, std::int64_t, std::int64_t>(
            "select src, dst, amount from ledger order by id desc limit 20");
    }
    ++t.reads;
}

auto worker(db::sqlite::Pool& pool, const Options& o, Clock::time_point deadline, std::uint64_t seed, Tally& t)
    -> void {
    Rng rng{.s = seed};
    t.read_ns.reserve(1U << 20U);
    t.write_ns.reserve(1U << 16U);
    while (Clock::now() < deadline) {
        const bool write = rng.below(100) < o.write_pct;
        const auto t0 = Clock::now();
        try {
            if (write) {
                transfer(pool, o, rng, t);
                t.write_ns.push_back(elapsed_ns(t0));
            } else {
                read(pool, o, rng, t);
                t.read_ns.push_back(elapsed_ns(t0));
            }
        } catch (const std::exception& e) {
            if (t.errors++ == 0) {
                t.first_error = e.what();
            }
        }
    }
}

auto run_load(db::sqlite::Pool& pool, const Options& o, std::chrono::seconds duration) -> Tally {
    std::vector<Tally> tallies(static_cast<std::size_t>(o.threads));
    const auto deadline = Clock::now() + duration;
    {
        std::vector<std::jthread> threads;
        threads.reserve(tallies.size());
        for (std::size_t i = 0; i < tallies.size(); ++i) {
            threads.emplace_back(
                [&, i] -> void { worker(pool, o, deadline, 0x9E3779B97F4A7C15ULL * (i + 1), tallies.at(i)); });
        }
    }
    Tally all;
    for (auto& t : tallies) {
        all.reads += t.reads;
        all.writes += t.writes;
        all.rollbacks += t.rollbacks;
        all.sum_violations += t.sum_violations;
        if (all.errors == 0 && t.errors != 0) {
            all.first_error = t.first_error;
        }
        all.errors += t.errors;
        all.read_ns.insert(all.read_ns.end(), t.read_ns.begin(), t.read_ns.end());
        all.write_ns.insert(all.write_ns.end(), t.write_ns.begin(), t.write_ns.end());
    }
    return all;
}

auto percentile(std::vector<std::uint32_t>& v, double p) -> std::uint32_t {
    if (v.empty()) {
        return 0;
    }
    const auto k = static_cast<std::ptrdiff_t>(p * static_cast<double>(v.size() - 1));
    const auto nth = v.begin() + k;
    std::ranges::nth_element(v, nth);
    return *nth;
}

struct Verdict {
    bool sum_ok = false;
    bool ledger_ok = false;
    std::string integrity; // "ok", "FAILED" or "unsupported"
    std::int64_t ledger_rows = 0;

    [[nodiscard]] auto ok() const -> bool {
        return sum_ok && ledger_ok && integrity != "FAILED";
    }
};

auto verify(db::sqlite::Pool& pool, const Options& o) -> Verdict {
    Verdict v;
    db::sqlite::Handle<db::Read> h(pool);
    v.sum_ok = h.scalar<std::int64_t>("select sum(balance) from accounts").value_or(-1) == o.accounts * k_start_balance;

    // Replay the ledger: every balance must equal its start plus what the ledger says moved.
    std::vector<std::int64_t> expect(static_cast<std::size_t>(o.accounts) + 1, k_start_balance);
    const auto moves = h.query_as<std::int64_t, std::int64_t, std::int64_t>("select src, dst, amount from ledger");
    v.ledger_rows = static_cast<std::int64_t>(moves.size());
    bool in_range = true;
    for (const auto& [src, dst, amount] : moves) {
        if (src < 1 || src > o.accounts || dst < 1 || dst > o.accounts) {
            in_range = false;
            break;
        }
        expect.at(static_cast<std::size_t>(src)) -= amount;
        expect.at(static_cast<std::size_t>(dst)) += amount;
    }
    const auto balances = h.query_as<std::int64_t, std::int64_t>("select id, balance from accounts");
    v.ledger_ok = in_range && std::cmp_equal(balances.size(), o.accounts) &&
                  std::ranges::all_of(balances, [&](const auto& row) -> bool {
                      const auto [id, balance] = row;
                      return id >= 1 && id <= o.accounts && expect.at(static_cast<std::size_t>(id)) == balance;
                  });
    try {
        const auto r = h.query("PRAGMA integrity_check");
        v.integrity = (r.size() == 1 && r.front().size() == 1 && r.front().front() == "ok") ? "ok" : "FAILED";
    } catch (const std::exception&) {
        v.integrity = "unsupported";
    }
    return v;
}

auto remove_db(const std::string& path) -> void {
    std::error_code ec;
    for (const char* suffix : {"", "-wal", "-shm", "-journal", "-log"}) {
        std::filesystem::remove(path + suffix, ec);
    }
}

auto create_schema(db::sqlite::Pool& pool, const Options& o) -> void {
    db::sqlite::Handle<db::Write> h(pool);
    h.exec("create table accounts (id integer primary key, balance integer not null)");
    h.exec("create table ledger (id integer primary key autoincrement, src integer not null, "
           "dst integer not null, amount integer not null, note text not null)");
    db::sqlite::Transaction tx(h);
    for (int id = 1; id <= o.accounts; ++id) {
        h.exec("insert into accounts (id, balance) values (?, ?)", id, k_start_balance);
    }
    tx.commit();
}

// The child of a crash round: writes as fast as it can until the parent kills it.
[[noreturn]] auto crash_child(const Options& o) -> void {
    try {
        db::sqlite::Pool pool(o.path, o.threads);
        Options heavy = o;
        heavy.write_pct = 90;
        (void)run_load(pool, heavy, std::chrono::seconds(30));
    } catch (const std::exception& e) {
        std::println(stderr, "crash child: {}", e.what());
        std::_Exit(2);
    }
    std::_Exit(0);
}

struct CrashResult {
    int recovered = 0;
    int rounds = 0;
    std::int64_t rows_added = 0; // ledger rows that survived the kills
    std::string first_failure;
};

auto crash_rounds(const Options& o, const char* self, std::int64_t rows_before) -> CrashResult {
    CrashResult res;
    std::int64_t rows = rows_before;
    for (int round = 0; round < o.crash_rounds; ++round) {
        ++res.rounds;
        const std::string threads = std::to_string(o.threads);
        const std::string accounts = std::to_string(o.accounts);
        // The child runs with the same cache and mapping settings as the load did.
        const std::string stmt_cache = std::to_string(db::sqlite::statement_cache_capacity());
        const std::string mmap_mb = std::to_string(db::sqlite::mmap_size() / (std::int64_t{1024} * 1024));
        const ::pid_t pid = ::fork();
        if (pid < 0) {
            res.first_failure = "fork failed";
            break;
        }
        if (pid == 0) {
            // A fresh process image: nothing of the parent's engine state is inherited.
            std::array<const char*, 13> argv = {self,           "--crash-child",    "--path",     o.path.c_str(),
                                                "--threads",    threads.c_str(),    "--accounts", accounts.c_str(),
                                                "--stmt-cache", stmt_cache.c_str(), "--mmap-mb",  mmap_mb.c_str(),
                                                nullptr};
            ::execv(self, const_cast<char* const*>(argv.data())); // NOLINT(cppcoreguidelines-pro-type-const-cast)
            std::_Exit(127);
        }
        // Kill at a different point each round, always mid-load.
        std::this_thread::sleep_for(std::chrono::milliseconds(200 + ((round * 137) % 500)));
        ::kill(pid, SIGKILL);
        int status = 0;
        ::waitpid(pid, &status, 0);
        const bool killed =
            WIFSIGNALED(status); // NOLINT(readability-simplify-boolean-expr): the macro's own expression
        if (!killed) {
            res.first_failure = std::format("round {}: child exited on its own (status {})", round + 1, status);
            continue;
        }
        try {
            db::sqlite::Pool pool(o.path, 1);
            const Verdict v = verify(pool, o);
            if (v.ok()) {
                ++res.recovered;
                res.rows_added += v.ledger_rows - rows;
                rows = v.ledger_rows;
            } else if (res.first_failure.empty()) {
                res.first_failure = std::format("round {}: sum {} ledger {} integrity {}", round + 1,
                                                v.sum_ok ? "ok" : "FAILED", v.ledger_ok ? "ok" : "FAILED", v.integrity);
            }
        } catch (const std::exception& e) {
            if (res.first_failure.empty()) {
                res.first_failure = std::format("round {}: reopen failed: {}", round + 1, e.what());
            }
        }
    }
    return res;
}

auto parse_int(std::string_view text, int min, int max) -> std::optional<int> {
    int value = 0;
    const char* const end = std::to_address(text.end());
    const auto [ptr, ec] = std::from_chars(std::to_address(text.begin()), end, value);
    if (ec != std::errc{} || ptr != end || value < min || value > max) {
        return std::nullopt;
    }
    return value;
}

auto usage() -> int {
    std::println(stderr, "usage: sqlite_torture [--seconds N] [--threads N] [--accounts N] [--write-pct N]\n"
                         "                      [--crash-rounds N] [--path <db file>]\n"
                         "                      [--stmt-cache N] [--mmap-mb N]   (0 turns either off)");
    return 2;
}

struct IntOption {
    std::string_view flag;
    int Options::* field;
    int min;
    int max;
};
constexpr std::array<IntOption, 7> k_int_options = {{
    {.flag = "--seconds", .field = &Options::seconds, .min = 1, .max = 3600},
    {.flag = "--threads", .field = &Options::threads, .min = 1, .max = 256},
    {.flag = "--accounts", .field = &Options::accounts, .min = 2, .max = 1'000'000},
    {.flag = "--write-pct", .field = &Options::write_pct, .min = 0, .max = 100},
    {.flag = "--crash-rounds", .field = &Options::crash_rounds, .min = 0, .max = 1000},
    {.flag = "--stmt-cache", .field = &Options::stmt_cache, .min = 0, .max = 1'000'000},
    {.flag = "--mmap-mb", .field = &Options::mmap_mb, .min = 0, .max = 1'000'000},
}};

auto parse_args(const std::vector<std::string_view>& args) -> std::optional<Options> {
    Options o;
    for (std::size_t i = 1; i < args.size(); ++i) {
        const std::string_view a = args.at(i);
        if (a == "--crash-child") {
            o.crash_child = true;
            continue;
        }
        if (i + 1 >= args.size()) {
            return std::nullopt;
        }
        const std::string_view value = args.at(++i);
        if (a == "--path") {
            o.path = value;
            continue;
        }
        const auto* const opt = std::ranges::find(k_int_options, a, &IntOption::flag);
        if (opt == k_int_options.end()) {
            return std::nullopt;
        }
        const auto n = parse_int(value, opt->min, opt->max);
        if (!n) {
            return std::nullopt;
        }
        o.*opt->field = *n;
    }
    return o;
}

auto fmt_ns(std::uint32_t ns) -> std::string {
    if (ns < 1000) {
        return std::format("{} ns", ns);
    }
    if (ns < 1'000'000) {
        return std::format("{:.1f} us", ns / 1e3);
    }
    return std::format("{:.2f} ms", ns / 1e6);
}

auto run(Options o, const char* self) -> int {
    const std::string engine(db::sqlite::engine());
    if (o.path.empty()) {
        o.path = std::format("/tmp/revet_torture_{}_{}.db", engine, ::getpid());
    }
    remove_db(o.path);

    Tally load;
    Verdict live;
    Verdict reopened;
    {
        db::sqlite::Pool pool(o.path, o.threads);
        create_schema(pool, o);
        load = run_load(pool, o, std::chrono::seconds(o.seconds));
        live = verify(pool, o);
    }
    {
        db::sqlite::Pool pool(o.path, 1);
        reopened = verify(pool, o);
    }
    // Every committed transfer wrote one ledger row, and no abandoned one did.
    const bool rows_ok = std::cmp_equal(live.ledger_rows, load.writes) && reopened.ledger_rows == live.ledger_rows;
    const CrashResult crash = crash_rounds(o, self, reopened.ledger_rows);
    remove_db(o.path);

    const bool checks_ok = live.ok() && reopened.ok() && rows_ok && load.sum_violations == 0;
    const bool crash_ok = crash.recovered == crash.rounds;
    const auto secs = static_cast<double>(o.seconds);
    const std::uint32_t r50 = percentile(load.read_ns, 0.50);
    const std::uint32_t r99 = percentile(load.read_ns, 0.99);
    const std::uint32_t w50 = percentile(load.write_ns, 0.50);
    const std::uint32_t w99 = percentile(load.write_ns, 0.99);
    const auto mark = [](bool ok) -> const char* { return ok ? "ok" : "FAILED"; };

    std::println("engine    {} {}", engine, db::sqlite::engine_version());
    std::println("load      {} threads, {} s, {}% writes, {} accounts", o.threads, o.seconds, o.write_pct, o.accounts);
    std::println("reads     {:>10} {:>10.0f}/s   p50 {:>9}  p99 {:>9}", load.reads,
                 static_cast<double>(load.reads) / secs, fmt_ns(r50), fmt_ns(r99));
    std::println("writes    {:>10} {:>10.0f}/s   p50 {:>9}  p99 {:>9}", load.writes,
                 static_cast<double>(load.writes) / secs, fmt_ns(w50), fmt_ns(w99));
    std::println("abandoned {:>10}", load.rollbacks);
    std::println("errors    {:>10}{}", load.errors, load.errors != 0 ? "   first: " + load.first_error : "");
    std::println("checks    sum {} · ledger {} · rows {} · integrity {} · reopen {} · readers saw {} bad totals",
                 mark(live.sum_ok), mark(live.ledger_ok), mark(rows_ok), live.integrity, mark(reopened.ok()),
                 load.sum_violations);
    std::println("crash     {}/{} kills recovered, {} rows written under kill{}", crash.recovered, crash.rounds,
                 crash.rows_added, crash.first_failure.empty() ? "" : "   first: " + crash.first_failure);
    std::println(
        "RESULT engine={} version={} threads={} seconds={} write_pct={} reads_per_s={:.0f} writes_per_s={:.0f} "
        "read_p50_ns={} read_p99_ns={} write_p50_ns={} write_p99_ns={} errors={} checks={} integrity={} "
        "crash={}/{}",
        engine, db::sqlite::engine_version(), o.threads, o.seconds, o.write_pct, static_cast<double>(load.reads) / secs,
        static_cast<double>(load.writes) / secs, r50, r99, w50, w99, load.errors, mark(checks_ok), live.integrity,
        crash.recovered, crash.rounds);
    return checks_ok && crash_ok ? 0 : 1;
}

} // namespace

auto main(int argc, char** argv) -> int {
    try {
        const std::vector<std::string_view> args(
            argv, argv + argc); // NOLINT(cppcoreguidelines-pro-bounds-pointer-arithmetic)
        const auto options = parse_args(args);
        if (!options) {
            return usage();
        }
        if (options->stmt_cache >= 0) {
            db::sqlite::statement_cache_capacity() = static_cast<std::size_t>(options->stmt_cache);
        }
        if (options->mmap_mb >= 0) {
            db::sqlite::mmap_size() = std::int64_t{options->mmap_mb} * 1024 * 1024;
        }
        if (options->crash_child) {
            if (options->path.empty()) {
                return usage();
            }
            crash_child(*options);
        }
        return run(*options, *argv);
    } catch (const std::exception& e) {
        (void)std::fputs("sqlite_torture: ", stderr);
        (void)std::fputs(e.what(), stderr);
        (void)std::fputs("\n", stderr);
    } catch (...) {
        (void)std::fputs("sqlite_torture: unknown error\n", stderr);
    }
    return 1;
}
