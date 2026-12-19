#pragma once
// Threads that outlive the code that starts them: connection handlers, scheduled jobs, the CLI's watchers.
// They are owned here instead of detached. Finished threads are reaped as new
// ones start; at exit every thread is asked to stop, then joined.

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <exception>
#include <memory>
#include <mutex>
#include <stop_token>
#include <thread>
#include <utility>
#include <vector>

namespace revet::background {

class Threads {
public:
    Threads() = default;
    Threads(const Threads&) = delete;
    auto operator=(const Threads&) -> Threads& = delete;
    Threads(Threads&&) = delete;
    auto operator=(Threads&&) -> Threads& = delete;

    // Asks every thread to stop, then joins them all.
    ~Threads() {
        std::vector<Entry> to_join;
        {
            const std::scoped_lock lock(mu_);
            shutting_down_ = true;
            to_join = std::move(threads_);
            threads_.clear();
        }
        std::ranges::for_each(to_join, [](Entry& e) -> void { e.thread.request_stop(); });
    }

    // Runs f(stop_token) on a new thread. Returns false if shutting down (f is not started).
    template<typename F>
    auto spawn(F f) -> bool {
        const auto done = std::make_shared<std::atomic<bool>>(false);
        std::vector<Entry> finished;
        {
            const std::scoped_lock lock(mu_);
            if (shutting_down_) {
                return false;
            }
            for (auto it = threads_.begin(); it != threads_.end();) {
                if (it->done->load()) {
                    finished.push_back(std::move(*it));
                    it = threads_.erase(it);
                } else {
                    ++it;
                }
            }
            // NOLINTNEXTLINE(bugprone-exception-escape): the thread body catches everything f throws
            threads_.push_back(
                {.thread = std::jthread([f = std::move(f), done](const std::stop_token& stop) mutable -> void {
                     // An escaping exception would end the process; report it and let the thread finish.
                     try {
                         f(stop);
                     } catch (const std::exception& e) {
                         (void)std::fputs("background thread failed: ", stderr);
                         (void)std::fputs(e.what(), stderr);
                         (void)std::fputc('\n', stderr);
                     } catch (...) {
                         (void)std::fputs("background thread failed\n", stderr);
                     }
                     done->store(true);
                 }),
                 .done = done});
        }
        return true;
    }

private:
    struct Entry {
        std::jthread thread;
        std::shared_ptr<std::atomic<bool>> done;
    };
    std::mutex mu_;
    std::vector<Entry> threads_;
    bool shutting_down_ = false;
};

// The process-wide owner. Constructed on first use, so it is destroyed (and joins) before anything
// constructed earlier, such as the logger.
inline auto threads() -> Threads& {
    static Threads owner;
    return owner;
}

// Runs f(stop_token) on a thread owned by threads(). Returns false during shutdown.
template<typename F>
auto spawn(F f) -> bool {
    return threads().spawn(std::move(f));
}

} // namespace revet::background
