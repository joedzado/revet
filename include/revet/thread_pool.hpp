#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <queue>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

#include "detail/stderr.hpp"

class WorkerPool {
public:
    WorkerPool(WorkerPool&&) = delete;
    auto operator=(WorkerPool&&) -> WorkerPool& = delete;
    explicit WorkerPool(int n) {
        if (n <= 0) {
            throw std::invalid_argument("WorkerPool: thread count must be positive");
        }
        workers_.reserve(static_cast<size_t>(n));
        try {
            for (int i = 0; i < n; ++i) {
                workers_.emplace_back([this] -> void { run(); });
            }
        } catch (...) {
            shutdown();
            throw;
        }
    }

    ~WorkerPool() {
        shutdown();
    }

    WorkerPool(const WorkerPool&) = delete;
    auto operator=(const WorkerPool&) -> WorkerPool& = delete;

    void submit(std::function<void()> f) {
        {
            const std::scoped_lock lock(mu_);
            queue_.push(std::move(f));
        }
        cv_.notify_one();
    }

    [[nodiscard]] auto size() const -> int {
        return static_cast<int>(workers_.size());
    }

private:
    void shutdown() noexcept {
        {
            const std::scoped_lock lock(mu_);
            stop_ = true;
        }
        cv_.notify_all();
        for (auto& w : workers_) {
            if (w.joinable()) {
                w.join();
            }
        }
    }

    void run() {
        while (true) {
            std::function<void()> task;
            {
                std::unique_lock lock(mu_);
                cv_.wait(lock, [this] -> bool { return stop_ || !queue_.empty(); });
                if (stop_ && queue_.empty()) {
                    return;
                }
                task = std::move(queue_.front());
                queue_.pop();
            }
            try {
                task();
            } catch (const std::exception& e) {
                revet::detail::report("worker task failed", e.what());
            } catch (...) {
                revet::detail::report("worker task failed: unknown exception");
            }
        }
    }

    std::queue<std::function<void()>> queue_;
    std::mutex mu_;
    std::condition_variable cv_;
    bool stop_ = false;
    std::vector<std::thread> workers_;
};

// Global pool singletons — created by web::listen()
namespace web::detail {

// The request a database connection is leased to. Unlike a thread id, it follows an async handler
// across co_await.
using LeaseOwner = std::uint64_t;

inline auto new_lease_owner() noexcept -> LeaseOwner {
    static std::atomic<LeaseOwner> counter{1};
    return counter.fetch_add(1, std::memory_order_relaxed);
}

// Outside an async handler, each thread is its own owner.
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables): set per request by LeaseOwnerScope
inline thread_local LeaseOwner current_lease_owner = new_lease_owner();

// Not inlined: inside a coroutine, the compiler could keep the address of the old thread's
// variable across a co_await.
[[gnu::noinline]] inline auto lease_owner() -> LeaseOwner {
    return current_lease_owner;
}

[[gnu::noinline]] inline auto exchange_lease_owner(LeaseOwner owner) -> LeaseOwner {
    return std::exchange(current_lease_owner, owner);
}

class LeaseOwnerScope {
public:
    explicit LeaseOwnerScope(LeaseOwner owner) : prev_(exchange_lease_owner(owner)) {}
    LeaseOwnerScope(const LeaseOwnerScope&) = delete;
    auto operator=(const LeaseOwnerScope&) -> LeaseOwnerScope& = delete;
    LeaseOwnerScope(LeaseOwnerScope&&) = delete;
    auto operator=(LeaseOwnerScope&&) -> LeaseOwnerScope& = delete;
    ~LeaseOwnerScope() {
        (void)exchange_lease_owner(prev_);
    }

private:
    LeaseOwner prev_;
};

inline auto pool_mutex() -> std::mutex& {
    static std::mutex mu;
    return mu;
}

inline auto request_pool() -> std::unique_ptr<WorkerPool>& {
    static std::unique_ptr<WorkerPool> p;
    return p;
}

inline auto io_pool() -> std::unique_ptr<WorkerPool>& {
    static std::unique_ptr<WorkerPool> p;
    return p;
}

inline void io_submit(std::function<void()> f) {
    {
        const std::scoped_lock lock(pool_mutex());
        if (WorkerPool* p = io_pool().get(); p != nullptr) {
            p->submit(std::move(f));
            return;
        }
    }
    // No I/O pool initialized: run inline rather than silently dropping the coroutine.
    f();
}

} // namespace web::detail
