#pragma once

#include <chrono>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace http {

// HTTP response. status_code == 0 means transport failure (DNS, connect,
// timeout, etc.) — distinct from any real HTTP status.
struct Response {
    int status_code = 0;
    std::string body;
    std::map<std::string, std::string> headers;

    // True iff the response is a successful HTTP 2xx. Transport failures
    // (status_code == 0) and 4xx/5xx are false.
    [[nodiscard]] auto ok() const -> bool {
        return status_code >= 200 && status_code < 300;
    }
    explicit operator bool() const {
        return ok();
    }
};

// Thrown by generated API client functions (apis.hpp) on non-2xx responses
// and transport failures. status_code == 0 means transport failure.
class Error : public std::runtime_error {
public:
    Error(int status, std::string body)
        : std::runtime_error(status == 0 ? ("http transport error: " + body)
                                         : ("http error " + std::to_string(status) + ": " + body)),
          status_code(status), body(std::move(body)) {}

    int status_code;
    std::string body;
};

// Abstract HTTP client interface
class Client {
public:
    Client(Client&&) = delete;
    auto operator=(Client&&) -> Client& = delete;
    Client() = default;
    virtual ~Client() = default;

    Client(const Client&) = delete;
    auto operator=(const Client&) -> Client& = delete;

    virtual auto execute(const std::string& method, const std::string& url,
                         const std::map<std::string, std::string>& headers, const std::string& body) -> Response = 0;
};

// Production HTTP client using libcurl
class CurlClient final : public Client {
public:
    struct Options {
        std::chrono::seconds connect_timeout{10};
        std::chrono::seconds total_timeout{30};
        size_t max_response_bytes = 64UL * 1024UL * 1024UL;
    };

    CurlClient() = default;
    explicit CurlClient(Options options) : options_(options) {}

    auto execute(const std::string& method, const std::string& url, const std::map<std::string, std::string>& headers,
                 const std::string& body) -> Response override;

private:
    Options options_;
};

// A client for app tests: answers stubbed (method, exact URL) pairs, 404 otherwise, and records every call.
// Install it with global::set_client(). Not thread-safe.
class MockClient final : public Client {
public:
    void stub(const std::string& method, const std::string& url, const Response& response) {
        stubs_[method + ":" + url] = response;
    }

    void clear() {
        stubs_.clear();
        call_history_.clear();
    }

    [[nodiscard]] auto history() const -> const auto& {
        return call_history_;
    }

    auto execute(const std::string& method, const std::string& url, const std::map<std::string, std::string>& headers,
                 const std::string& body) -> Response override;

private:
    struct Call {
        std::string method;
        std::string url;
        std::map<std::string, std::string> headers;
        std::string body;
    };

    std::map<std::string, Response> stubs_;
    std::vector<Call> call_history_;
};

// Global client management
namespace global {
auto default_client() -> Client&;
auto default_client_ptr() -> std::shared_ptr<Client>;
void set_client(std::shared_ptr<Client> client);
} // namespace global

} // namespace http
