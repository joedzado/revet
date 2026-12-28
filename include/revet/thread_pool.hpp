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

#include "task.hpp"

class WorkerPool {
public:
    WorkerPool(WorkerPool&&) = delete;
    auto operator=(WorkerPool&&) -> WorkerPool& = delete;
    explicit WorkerPool(int n);
    ~WorkerPool();
    WorkerPool(const WorkerPool&) = delete;
    auto operator=(const WorkerPool&) -> WorkerPool& = delete;

    void submit(std::function<void()> f);
    [[nodiscard]] auto size() const -> int;

private:
    void shutdown() noexcept;
    void run();

    std::queue<std::function<void()>> queue_;
    std::mutex mu_;
    std::condition_variable cv_;
    bool stop_ = false;
    std::vector<std::thread> workers_;
};

// Global pool singletons — created by web::listen()
namespace web::detail {
auto pool_mutex() -> std::mutex&;
auto request_pool() -> std::unique_ptr<WorkerPool>&;
auto io_pool() -> std::unique_ptr<WorkerPool>&;
} // namespace web::detail
