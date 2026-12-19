#include <algorithm>
#include <array>
#include <cctype>
#include <curl/curl.h>
#include <format>
#include <limits>
#include <mutex>
#include <revet/http_client.hpp>
#include <span>
#include <string>
#include <string_view>

#include "curl_global.hpp"

namespace http {

// ── CurlClient ───────────────────────────────────────────────────────────────

namespace { // NOLINT(google-readability-anonymous-namespace-comments)

struct WriteState {
    std::string* body = nullptr;
    size_t max_bytes = 64UL * 1024UL * 1024UL;
    bool overflow = false;
};

auto write_callback(void* contents, size_t size, size_t nmemb, void* userp) -> size_t {
    if (size != 0 && nmemb > std::numeric_limits<size_t>::max() / size) {
        return 0;
    }
    const size_t total = size * nmemb;
    auto* state = static_cast<WriteState*>(userp);
    if (total > state->max_bytes || state->body->size() > state->max_bytes - total) {
        state->overflow = true;
        return 0;
    }
    try {
        state->body->append(static_cast<char*>(contents), total);
    } catch (...) {
        return 0;
    }
    return total;
}

struct HeaderState {
    std::map<std::string, std::string>* headers = nullptr;
    size_t max_headers = 256;
    size_t max_header_bytes = 65536;
    size_t used_bytes = 0;
};

auto header_callback(const char* buffer, size_t size, size_t nitems, void* userp) -> size_t {
    if (size != 0 && nitems > std::numeric_limits<size_t>::max() / size) {
        return 0;
    }
    const size_t total = size * nitems;
    auto* state = static_cast<HeaderState*>(userp);
    try {
        std::string_view line(buffer, total);
        while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) {
            line.remove_suffix(1);
        }
        if (line.starts_with("HTTP/")) {
            state->headers->clear();
            state->used_bytes = 0;
            return total;
        }
        const auto colon = line.find(':');
        if (colon != std::string_view::npos) {
            std::string key(line.substr(0, colon));
            std::string_view val = line.substr(colon + 1);
            while (!val.empty() && (val.front() == ' ' || val.front() == '\t')) {
                val.remove_prefix(1);
            }
            while (!val.empty() && (val.back() == ' ' || val.back() == '\t')) {
                val.remove_suffix(1);
            }
            std::ranges::transform(key, key.begin(),
                                   [](unsigned char c) -> char { return static_cast<char>(std::tolower(c)); });
            if (!key.empty()) {
                const auto it = state->headers->find(key);
                const size_t add = (it == state->headers->end()) ? (key.size() + val.size()) : (2 + val.size());
                if (add > state->max_header_bytes - state->used_bytes) {
                    return total; // ignore overflowed headers without aborting or OOMing
                }
                if (it == state->headers->end()) {
                    if (state->headers->size() < state->max_headers) {
                        state->headers->emplace(std::move(key), std::string(val));
                        state->used_bytes += add;
                    }
                } else {
                    it->second += ", ";
                    it->second += val;
                    state->used_bytes += add;
                }
            }
        }
    } catch (...) {
        return 0;
    }
    return total;
}

auto strip_crlf(std::string_view s) -> std::string {
    std::string out;
    out.reserve(s.size());
    for (const char c : s) {
        if (c != '\r' && c != '\n' && c != '\0') {
            out += c;
        }
    }
    return out;
}

auto iequals(std::string_view a, std::string_view b) -> bool {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a.at(i))) != std::tolower(static_cast<unsigned char>(b.at(i)))) {
            return false;
        }
    }
    return true;
}

class CurlPool {
public:
    CurlPool() = default;
    CurlPool(const CurlPool&) = delete;
    auto operator=(const CurlPool&) -> CurlPool& = delete;
    CurlPool(CurlPool&&) = delete;
    auto operator=(CurlPool&&) -> CurlPool& = delete;
    ~CurlPool() {
        for (CURL* h : std::span(idle_.data(), count_)) {
            curl_easy_cleanup(h);
        }
    }

    auto acquire() -> CURL* {
        {
            const std::scoped_lock lk(mu_);
            if (count_ > 0) {
                return idle_.at(--count_);
            }
        }
        return curl_easy_init();
    }

    void release(CURL* h) noexcept {
        if (h == nullptr) {
            return;
        }
        curl_easy_reset(h);
        {
            const std::scoped_lock lk(mu_);
            if (count_ < idle_.size()) {
                // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-constant-array-index,cppcoreguidelines-pro-bounds-avoid-unchecked-container-access)
                idle_[count_++] = h;
                return;
            }
        }
        curl_easy_cleanup(h);
    }

private:
    std::mutex mu_;
    std::array<CURL*, 16> idle_{};
    std::size_t count_ = 0;
};

auto curl_pool() -> CurlPool& {
    static CurlPool pool;
    return pool;
}

struct CurlHandle {
    CurlHandle() = default;
    CurlHandle(const CurlHandle&) = delete;
    auto operator=(const CurlHandle&) -> CurlHandle& = delete;
    CurlHandle(CurlHandle&&) = delete;
    auto operator=(CurlHandle&&) -> CurlHandle& = delete;
    CURL* h = curl_pool().acquire();
    ~CurlHandle() {
        if (h != nullptr) {
            curl_pool().release(h);
        }
    }
    explicit operator bool() const {
        return h != nullptr;
    }
};

struct CurlHeaders {
    CurlHeaders() = default;
    CurlHeaders(const CurlHeaders&) = delete;
    auto operator=(const CurlHeaders&) -> CurlHeaders& = delete;
    CurlHeaders(CurlHeaders&&) = delete;
    auto operator=(CurlHeaders&&) -> CurlHeaders& = delete;
    curl_slist* list = nullptr;
    auto append(const std::string& header) -> bool {
        curl_slist* next = curl_slist_append(list, header.c_str());
        if (next == nullptr) {
            return false;
        }
        list = next;
        return true;
    }
    ~CurlHeaders() {
        if (list != nullptr) {
            curl_slist_free_all(list);
        }
    }
};

} // namespace

auto CurlClient::execute(const std::string& method, const std::string& url,
                         const std::map<std::string, std::string>& headers, const std::string& body) -> Response {
    if (!web::detail::curl_ready()) {
        return Response{.status_code = 0, .body = "curl failed to initialise", .headers = {}};
    }

    const CurlHandle curl;
    if (!curl) {
        return Response{.status_code = 0, .body = "Failed to initialize curl", .headers = {}};
    }

    curl_easy_setopt(curl.h, CURLOPT_URL, url.c_str());
    if (iequals(method, "HEAD")) {
        curl_easy_setopt(curl.h, CURLOPT_NOBODY, 1L);
    } else {
        curl_easy_setopt(curl.h, CURLOPT_CUSTOMREQUEST, method.c_str());
    }
    curl_easy_setopt(curl.h, CURLOPT_CONNECTTIMEOUT, static_cast<long>(options_.connect_timeout.count()));
    curl_easy_setopt(curl.h, CURLOPT_TIMEOUT, static_cast<long>(options_.total_timeout.count()));
    curl_easy_setopt(curl.h, CURLOPT_NOSIGNAL, 1L);
#if LIBCURL_VERSION_NUM >= 0x075500
    curl_easy_setopt(curl.h, CURLOPT_PROTOCOLS_STR, "http,https");
#else
    curl_easy_setopt(curl.h, CURLOPT_PROTOCOLS, CURLPROTO_HTTP | CURLPROTO_HTTPS);
#endif

    std::string response_body;
    WriteState write_state{.body = &response_body, .max_bytes = options_.max_response_bytes};
    curl_easy_setopt(curl.h, CURLOPT_WRITEFUNCTION, write_callback);
    curl_easy_setopt(curl.h, CURLOPT_WRITEDATA, &write_state);

    std::map<std::string, std::string> response_headers;
    HeaderState header_state{.headers = &response_headers};
    curl_easy_setopt(curl.h, CURLOPT_HEADERFUNCTION, header_callback);
    curl_easy_setopt(curl.h, CURLOPT_HEADERDATA, &header_state);

    CurlHeaders header_list;
    bool has_content_type = false;
    for (const auto& [key, value] : headers) {
        std::string clean_key = strip_crlf(key);
        std::erase(clean_key, ':');
        if (clean_key.empty()) {
            continue;
        }
        if (iequals(clean_key, "content-type")) {
            has_content_type = true;
        }
        const std::string clean_val = strip_crlf(value);
        if (!header_list.append(std::format("{}: {}", clean_key, clean_val))) {
            return Response{.status_code = 0, .body = "Out of memory building request headers", .headers = {}};
        }
    }
    if (!body.empty() && !has_content_type && !header_list.append("Content-Type: application/json")) {
        return Response{.status_code = 0, .body = "Out of memory building request headers", .headers = {}};
    }
    if (header_list.list != nullptr) {
        curl_easy_setopt(curl.h, CURLOPT_HTTPHEADER, header_list.list);
    }

    if (!body.empty()) {
        curl_easy_setopt(curl.h, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(body.size()));
        curl_easy_setopt(curl.h, CURLOPT_POSTFIELDS, body.data());
    }

    const CURLcode res = curl_easy_perform(curl.h);
    long status_code = 0;
    curl_easy_getinfo(curl.h, CURLINFO_RESPONSE_CODE, &status_code);

    if (res != CURLE_OK) {
        // status_code 0 signals a transport failure (DNS, connect, timeout, …)
        // distinct from any real HTTP status the remote could send.
        if (write_state.overflow) {
            return Response{.status_code = 0, .body = "Response body exceeded maximum allowed size", .headers = {}};
        }
        return Response{
            .status_code = 0, .body = std::format("Curl error: {}", curl_easy_strerror(res)), .headers = {}};
    }

    return Response{.status_code = static_cast<int>(status_code),
                    .body = std::move(response_body),
                    .headers = std::move(response_headers)};
}

// ── MockClient ───────────────────────────────────────────────────────────────

auto MockClient::execute(const std::string& method, const std::string& url,
                         const std::map<std::string, std::string>& headers, const std::string& body) -> Response {
    call_history_.push_back({.method = method, .url = url, .headers = headers, .body = body});

    const std::string key = method + ":" + url;
    const auto it = stubs_.find(key);
    if (it != stubs_.end()) {
        return it->second;
    }

    return Response{.status_code = 404, .body = std::format("No stub for {}", key), .headers = {}};
}

// ── Global client management ──────────────────────────────────────────────────

namespace global {
namespace { // NOLINT(google-readability-anonymous-namespace-comments)
auto client_mutex() -> std::mutex& {
    static std::mutex mu;
    return mu;
}

auto client_slot() -> std::shared_ptr<Client>& {
    static std::shared_ptr<Client> client;
    return client;
}
} // namespace

auto default_client_ptr() -> std::shared_ptr<Client> {
    const std::scoped_lock lock(client_mutex());
    if (!client_slot()) {
        client_slot() = std::make_shared<CurlClient>();
    }
    return client_slot();
}

auto default_client() -> Client& {
    return *default_client_ptr();
}

void set_client(std::shared_ptr<Client> client) {
    const std::scoped_lock lock(client_mutex());
    client_slot() = std::move(client);
}
} // namespace global

} // namespace http
