#pragma once

#include <coroutine>
#include <exception>
#include <memory>
#include <revet/http_client.hpp>
#include <revet/thread_pool.hpp>
#include <string>
#include <utility>

namespace http {

// Awaitable wrapper — executes HTTP call on the I/O pool, frees calling coroutine
template<typename ResultType = Response>
class Awaitable {
public:
    explicit Awaitable(std::string method, std::string url, Client* client = nullptr)
        : method_(std::move(method)), url_(std::move(url)),
          owned_client_(client == nullptr ? global::default_client_ptr() : nullptr),
          client_(client != nullptr ? client : owned_client_.get()) {}

    [[nodiscard]] auto await_ready() const -> bool {
        return false;
    }

    void await_suspend(std::coroutine_handle<> h) {
        const web::detail::LeaseOwner owner = web::detail::lease_owner();
        auto work = [this, h, owner] mutable -> void {
            // The request's owner, through the work and the resumed handler.
            const web::detail::LeaseOwnerScope scope(owner);
            try {
                response_ = client_->execute(method_, url_, {}, "");
            } catch (...) {
                exception_ = std::current_exception();
            }
            h.resume();
        };
        web::detail::io_submit(std::move(work));
    }

    auto await_resume() -> ResultType {
        if (exception_) {
            std::rethrow_exception(exception_);
        }
        return std::move(response_);
    }

private:
    std::string method_;
    std::string url_;
    std::shared_ptr<Client> owned_client_;
    Client* client_;
    Response response_;
    std::exception_ptr exception_;
};

// Helper functions
inline auto get(const std::string& url, Client* client = nullptr) -> Awaitable<Response> {
    return Awaitable<Response>("GET", url, client);
}

inline auto post(const std::string& url, Client* client = nullptr) -> Awaitable<Response> {
    return Awaitable<Response>("POST", url, client);
}

inline auto put(const std::string& url, Client* client = nullptr) -> Awaitable<Response> {
    return Awaitable<Response>("PUT", url, client);
}

inline auto delete_(const std::string& url, Client* client = nullptr) -> Awaitable<Response> {
    return Awaitable<Response>("DELETE", url, client);
}

inline auto patch(const std::string& url, Client* client = nullptr) -> Awaitable<Response> {
    return Awaitable<Response>("PATCH", url, client);
}

inline auto head(const std::string& url, Client* client = nullptr) -> Awaitable<Response> {
    return Awaitable<Response>("HEAD", url, client);
}

inline auto options(const std::string& url, Client* client = nullptr) -> Awaitable<Response> {
    return Awaitable<Response>("OPTIONS", url, client);
}

} // namespace http
