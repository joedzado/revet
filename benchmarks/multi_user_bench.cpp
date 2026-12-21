#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <revet/db/sqlite_user_pools.hpp>
#include <revet/multi_user.hpp>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

namespace fs = std::filesystem;
namespace wu = web::user;

template<typename T>
inline void do_not_optimize(const T& val) {
    asm volatile("" : : "r,m"(val) : "memory");
}

struct TempDir {
    fs::path path;
    explicit TempDir(std::string_view tag) {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path = fs::temp_directory_path() / ("revet_mu_bench_" + std::string(tag) + "_" + std::to_string(stamp));
        fs::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
    TempDir(const TempDir&) = delete;
    auto operator=(const TempDir&) -> TempDir& = delete;
    TempDir(TempDir&&) = delete;
    auto operator=(TempDir&&) -> TempDir& = delete;
};

auto bench_guard_require() -> double {
    web::Context::current().reset();
    const auto mw = wu::require();
    web::Request req;
    req.method = web::Method::GET;
    req.path = web::Url("/notes");
    req.peer_ip = "127.0.0.1";
    req.headers.data["remote-user"] = "alice";

    auto handler = [](const web::Request&) -> web::Response {
        const auto u = wu::current();
        do_not_optimize(u);
        return {.body = "ok", .status = web::status::ok};
    };
    const std::vector<web::Middleware> chain{mw};

    constexpr int k_iters = 500'000;
    for (int i = 0; i < 5'000; ++i) {
        auto r = web::dispatch(req, handler, chain);
        do_not_optimize(r.status);
    }
    const auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < k_iters; ++i) {
        auto r = web::dispatch(req, handler, chain);
        do_not_optimize(r.status);
    }
    const auto dt = std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - t0).count();
    return dt / static_cast<double>(k_iters);
}

auto bench_guard_require_owner() -> double {
    web::Context::current().reset();
    const auto mw = wu::require_owner("alice");
    web::Request req;
    req.method = web::Method::GET;
    req.path = web::Url("/admin");
    req.peer_ip = "127.0.0.1";
    req.headers.data["remote-user"] = "alice";

    auto handler = [](const web::Request&) -> web::Response {
        const auto u = wu::current();
        do_not_optimize(u);
        return {.body = "ok", .status = web::status::ok};
    };
    const std::vector<web::Middleware> chain{mw};

    constexpr int k_iters = 500'000;
    for (int i = 0; i < 5'000; ++i) {
        auto r = web::dispatch(req, handler, chain);
        do_not_optimize(r.status);
    }
    const auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < k_iters; ++i) {
        auto r = web::dispatch(req, handler, chain);
        do_not_optimize(r.status);
    }
    const auto dt = std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - t0).count();
    return dt / static_cast<double>(k_iters);
}

auto bench_data_dir_env_owner() -> double {
    ::setenv("REVET_BENCH_OWNER", "owner0", 1);
    web::Context::current().reset();
    const wu::ScopedUser scope("alice");
    const fs::path base("/var/app/data");

    constexpr int k_iters = 1'000'000;
    for (int i = 0; i < 10'000; ++i) {
        auto p = wu::current_data_dir(base, "env:REVET_BENCH_OWNER");
        do_not_optimize(p);
    }
    const auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < k_iters; ++i) {
        auto p = wu::current_data_dir(base, "env:REVET_BENCH_OWNER");
        do_not_optimize(p);
    }
    const auto dt = std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - t0).count();
    ::unsetenv("REVET_BENCH_OWNER");
    return dt / static_cast<double>(k_iters);
}

auto bench_is_loopback_ip() -> double {
    constexpr std::array<std::string_view, 8> k_ips = {
        "127.0.0.1",    "::1",      "::ffff:127.0.0.1", "0:0:0:0:0:0:0:1",
        "192.168.1.42", "10.0.0.5", "2001:db8::1",      "[::ffff:127.0.0.1]",
    };
    constexpr int k_iters = 5'000'000;
    std::uint64_t acc = 0;
    for (int i = 0; i < 50'000; ++i) {
        acc += wu::is_loopback_ip(k_ips[static_cast<std::size_t>(i) & 7U]) ? 1U : 0U;
    }
    do_not_optimize(acc);
    const auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < k_iters; ++i) {
        acc += wu::is_loopback_ip(k_ips[static_cast<std::size_t>(i) & 7U]) ? 1U : 0U;
    }
    const auto dt = std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - t0).count();
    do_not_optimize(acc);
    return dt / static_cast<double>(k_iters);
}

auto bench_user_pools_hit() -> double {
    const TempDir dir("hit");
    db::sqlite::UserPools pools((dir.path / "app.db").string(), 2, 16, "owner0");
    pools.set_init([](db::sqlite::Handle<db::Write>& h) -> void {
        h.exec("CREATE TABLE IF NOT EXISTS kv (k INTEGER PRIMARY KEY, v TEXT)");
        h.exec("INSERT OR IGNORE INTO kv (k, v) VALUES (1, 'hello')");
    });

    const std::array<std::string, 8> users = {"owner0", "u1", "u2", "u3", "u4", "u5", "u6", "u7"};
    for (const auto& u : users) {
        (void)pools.handle_for<db::Read>(u);
    }

    constexpr int k_iters = 200'000;
    std::size_t total = 0;
    for (int i = 0; i < 2'000; ++i) {
        const auto h = pools.handle_for<db::Read>(users[static_cast<std::size_t>(i) & 7U]);
        total += h.scalar<std::string>("SELECT v FROM kv WHERE k = 1").value_or("").size();
    }
    do_not_optimize(total);
    const auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < k_iters; ++i) {
        const auto h = pools.handle_for<db::Read>(users[static_cast<std::size_t>(i) & 7U]);
        total += h.scalar<std::string>("SELECT v FROM kv WHERE k = 1").value_or("").size();
    }
    const auto dt = std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - t0).count();
    do_not_optimize(total);
    return dt / static_cast<double>(k_iters);
}

auto bench_user_pools_concurrent() -> double {
    const TempDir dir("conc");
    db::sqlite::UserPools pools((dir.path / "app.db").string(), 4, 32, "owner0");
    pools.set_init([](db::sqlite::Handle<db::Write>& h) -> void {
        h.exec("CREATE TABLE IF NOT EXISTS kv (k INTEGER PRIMARY KEY, v TEXT)");
        h.exec("INSERT OR IGNORE INTO kv (k, v) VALUES (1, 'hello')");
    });

    constexpr int k_users = 16;
    std::vector<std::string> users;
    users.reserve(k_users);
    users.emplace_back("owner0");
    for (int i = 1; i < k_users; ++i) {
        users.push_back("user" + std::to_string(i));
    }
    for (const auto& u : users) {
        (void)pools.handle_for<db::Read>(u);
    }

    constexpr int k_threads = 8;
    constexpr int k_per_thread = 40'000;
    std::atomic<std::size_t> sink{0};

    const auto t0 = std::chrono::steady_clock::now();
    std::vector<std::thread> workers;
    workers.reserve(k_threads);
    for (int t = 0; t < k_threads; ++t) {
        workers.emplace_back([&, t] -> void {
            std::size_t local = 0;
            for (int i = 0; i < k_per_thread; ++i) {
                const auto& u = users[static_cast<std::size_t>(i + t) % users.size()];
                const auto h = pools.handle_for<db::Read>(u);
                local += h.scalar<std::string>("SELECT v FROM kv WHERE k = 1").value_or("").size();
            }
            sink.fetch_add(local, std::memory_order_relaxed);
        });
    }
    for (auto& w : workers) {
        w.join();
    }
    const auto dt = std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - t0).count();
    do_not_optimize(sink.load());
    return dt / static_cast<double>(k_threads * k_per_thread);
}

auto bench_user_pools_list() -> double {
    const TempDir dir("list");
    db::sqlite::UserPools pools((dir.path / "app.db").string(), 1, 8, "owner0");
    (void)pools.handle_for<db::Read>("owner0");
    for (int i = 1; i < 64; ++i) {
        (void)pools.handle_for<db::Read>("user_" + std::to_string(i));
    }

    constexpr int k_iters = 5'000;
    std::size_t count = 0;
    for (int i = 0; i < 100; ++i) {
        count += pools.list_users().size();
    }
    do_not_optimize(count);
    const auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < k_iters; ++i) {
        count += pools.list_users().size();
    }
    const auto dt = std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - t0).count();
    do_not_optimize(count);
    return dt / static_cast<double>(k_iters);
}

} // namespace

auto main(int argc, char** argv) -> int {
    if (argc < 2) {
        std::cerr << "usage: multi_user_bench <guard_require|guard_require_owner|data_dir_env_owner|is_loopback_ip|"
                     "user_pools_hit|user_pools_concurrent|user_pools_list>\n";
        return 2;
    }
    const std::string_view name(argv[1]);
    double ns = 0.0;
    if (name == "guard_require") {
        ns = bench_guard_require();
    } else if (name == "guard_require_owner") {
        ns = bench_guard_require_owner();
    } else if (name == "data_dir_env_owner") {
        ns = bench_data_dir_env_owner();
    } else if (name == "is_loopback_ip") {
        ns = bench_is_loopback_ip();
    } else if (name == "user_pools_hit") {
        ns = bench_user_pools_hit();
    } else if (name == "user_pools_concurrent") {
        ns = bench_user_pools_concurrent();
    } else if (name == "user_pools_list") {
        ns = bench_user_pools_list();
    } else {
        std::cerr << "unknown bench: " << name << "\n";
        return 2;
    }
    std::cout << "ns/op: " << ns << "\n";
    return 0;
}
