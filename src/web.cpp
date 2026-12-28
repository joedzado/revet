#include <revet/web.hpp>
#include <revet/websocket.hpp>

#if defined(__ARM_NEON) || defined(__aarch64__)
#include <arm_neon.h>
#endif
#ifdef __ARM_FEATURE_CRC32
#include <arm_acle.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstring>
#include <expected>
#include <fcntl.h>
#include <format>
#include <memory>
#include <mutex>
#include <optional>
#include <poll.h>
#include <print>
#include <stop_token>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <sys/time.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>
#include <utility>
#include <vector>

namespace web::detail {

// Fast 64-bit non-cryptographic hash for embedded asset ETags (ARMv8 HW CRC32 or 64-bit mix).
// NOLINTBEGIN(cppcoreguidelines-pro-bounds-pointer-arithmetic,cppcoreguidelines-pro-type-reinterpret-cast)
auto etag_hash(std::string_view s) noexcept -> std::uint64_t {
    const auto* p = reinterpret_cast<const std::uint8_t*>(s.data());
    std::size_t n = s.size();
#ifdef __ARM_FEATURE_CRC32
    std::uint32_t c0 = 0xFFFFFFFFU;
    std::uint32_t c1 = 0x9E3779B9U;
    std::uint32_t c2 = 0x85EBCA6BU;
    std::uint32_t c3 = 0xC2B2AE35U;
    while (n >= 32) {
        std::uint64_t w0 = 0;
        std::uint64_t w1 = 0;
        std::uint64_t w2 = 0;
        std::uint64_t w3 = 0;
        std::memcpy(&w0, p, 8);
        std::memcpy(&w1, p + 8, 8);
        std::memcpy(&w2, p + 16, 8);
        std::memcpy(&w3, p + 24, 8);
        c0 = __crc32cd(c0, w0);
        c1 = __crc32cd(c1, w1);
        c2 = __crc32cd(c2, w2);
        c3 = __crc32cd(c3, w3);
        p += 32;
        n -= 32;
    }
    while (n >= 8) {
        std::uint64_t w = 0;
        std::memcpy(&w, p, 8);
        c0 = __crc32cd(c0, w);
        p += 8;
        n -= 8;
    }
    while (n > 0) {
        c0 = __crc32cb(c0, *p++);
        --n;
    }
    const std::uint64_t lo = static_cast<std::uint64_t>(c0 ^ c2);
    const std::uint64_t hi = static_cast<std::uint64_t>(c1 ^ c3);
    std::uint64_t h = (hi << 32U) | lo;
    h ^= h >> 33U;
    h *= 0xFF51AFD7ED558CCDULL;
    h ^= h >> 33U;
    return h;
#else
    std::uint64_t h = 0x9E3779B97F4A7C15ULL ^ static_cast<std::uint64_t>(n);
    while (n >= 8) {
        std::uint64_t w = 0;
        std::memcpy(&w, p, 8);
        h ^= w;
        h *= 0xBF58476D1CE4E5B9ULL;
        h ^= h >> 31U;
        p += 8;
        n -= 8;
    }
    while (n > 0) {
        h ^= *p++;
        h *= 0x94D049BB133111EBULL;
        --n;
    }
    return h ^ (h >> 31U);
#endif
}
// NOLINTEND(cppcoreguidelines-pro-bounds-pointer-arithmetic,cppcoreguidelines-pro-type-reinterpret-cast)

// NOLINTBEGIN(cppcoreguidelines-pro-bounds-pointer-arithmetic,cppcoreguidelines-pro-type-reinterpret-cast,cppcoreguidelines-pro-bounds-avoid-unchecked-container-access,cppcoreguidelines-pro-bounds-constant-array-index)
auto has_crlf_or_nul(std::string_view s) noexcept -> bool {
    const char* p = s.data();
    const std::size_t n = s.size();
    std::size_t i = 0;
#if defined(__ARM_NEON) || defined(__aarch64__)
    const uint8x16_t v_cr = vdupq_n_u8('\r');
    const uint8x16_t v_lf = vdupq_n_u8('\n');
    const uint8x16_t v_nul = vdupq_n_u8('\0');
    while (i + 32 <= n) {
        const uint8x16_t a = vld1q_u8(reinterpret_cast<const uint8_t*>(p + i));
        const uint8x16_t b = vld1q_u8(reinterpret_cast<const uint8_t*>(p + i + 16));
        const uint8x16_t ma = vorrq_u8(vorrq_u8(vceqq_u8(a, v_cr), vceqq_u8(a, v_lf)), vceqq_u8(a, v_nul));
        const uint8x16_t mb = vorrq_u8(vorrq_u8(vceqq_u8(b, v_cr), vceqq_u8(b, v_lf)), vceqq_u8(b, v_nul));
        if (vmaxvq_u8(vorrq_u8(ma, mb)) != 0) {
            return true;
        }
        i += 32;
    }
    if (i + 16 <= n) {
        const uint8x16_t a = vld1q_u8(reinterpret_cast<const uint8_t*>(p + i));
        const uint8x16_t ma = vorrq_u8(vorrq_u8(vceqq_u8(a, v_cr), vceqq_u8(a, v_lf)), vceqq_u8(a, v_nul));
        if (vmaxvq_u8(ma) != 0) {
            return true;
        }
        i += 16;
    }
#endif
    for (; i < n; ++i) {
        const char c = p[i];
        if (c == '\r' || c == '\n' || c == '\0') {
            return true;
        }
    }
    return false;
}

auto is_header_tchar_all(std::string_view s) noexcept -> bool {
    const char* p = s.data();
    const std::size_t n = s.size();
    std::size_t i = 0;
#if defined(__ARM_NEON) || defined(__aarch64__)
    const uint8x16_t v_a = vdupq_n_u8('a');
    const uint8x16_t v_A = vdupq_n_u8('A');
    const uint8x16_t v_0 = vdupq_n_u8('0');
    const uint8x16_t v_26 = vdupq_n_u8(26);
    const uint8x16_t v_10 = vdupq_n_u8(10);
    const uint8x16_t v_dash = vdupq_n_u8('-');
    const uint8x16_t v_under = vdupq_n_u8('_');
    while (i + 16 <= n) {
        const uint8x16_t v = vld1q_u8(reinterpret_cast<const uint8_t*>(p + i));
        const uint8x16_t common =
            vorrq_u8(vorrq_u8(vcltq_u8(vsubq_u8(v, v_a), v_26), vcltq_u8(vsubq_u8(v, v_A), v_26)),
                     vorrq_u8(vcltq_u8(vsubq_u8(v, v_0), v_10), vorrq_u8(vceqq_u8(v, v_dash), vceqq_u8(v, v_under))));
        if (vminvq_u8(common) == 0) {
            for (std::size_t k = 0; k < 16; ++k) {
                if (!is_header_tchar(p[i + k])) {
                    return false;
                }
            }
        }
        i += 16;
    }
#endif
    for (; i < n; ++i) {
        if (!is_header_tchar(p[i])) {
            return false;
        }
    }
    return true;
}
// NOLINTEND(cppcoreguidelines-pro-bounds-pointer-arithmetic,cppcoreguidelines-pro-type-reinterpret-cast,cppcoreguidelines-pro-bounds-avoid-unchecked-container-access,cppcoreguidelines-pro-bounds-constant-array-index)

// A listening socket, or the reason there isn't one. Empty address → every interface.
auto open_listener(const std::string& address, int port) -> std::expected<int, std::string> {
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<uint16_t>(port));
    addr.sin_addr.s_addr = INADDR_ANY;
    if (!address.empty() && inet_pton(AF_INET, address.c_str(), &addr.sin_addr) != 1) {
        return std::unexpected(std::format("not an IPv4 address: {}", address));
    }
    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return std::unexpected("socket failed");
    }
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg)
    (void)::fcntl(fd, F_SETFD, FD_CLOEXEC);
    int opt = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    if (bind(fd, c_api::sockaddr_of(addr), sizeof(addr)) < 0 || ::listen(fd, SOMAXCONN) < 0) {
        const std::string reason = std::strerror(errno);
        close(fd);
        return std::unexpected(std::format("can't listen on {}:{}: {}", address.empty() ? "*" : address, port, reason));
    }
    return fd;
}

// Runs route guards and global middleware. A response means do not take over the socket.
auto sse_gate(const Request& req, const std::vector<Middleware>& guards, std::string* out_user)
    -> std::optional<Response> {
    bool reached = false;
    const auto sentinel = [&reached, out_user](const Request&) -> Response {
        reached = true;
        if (out_user != nullptr) {
            *out_user = Context::current().user;
        }
        return {};
    };
    Response refused = dispatch(req, sentinel, guards);
    if (reached) {
        return std::nullopt;
    }
    return refused;
}

namespace {
constexpr int k_max_sse_connections = 256;

// Counts open SSE connections process-wide; holds one slot for its lifetime.
class SseSlot {
public:
    [[nodiscard]] static auto acquire() -> std::optional<SseSlot> {
        auto& live = counter();
        if (live.fetch_add(1) >= k_max_sse_connections) {
            live.fetch_sub(1);
            return std::nullopt;
        }
        return SseSlot{};
    }
    SseSlot(SseSlot&& other) noexcept : owns_(std::exchange(other.owns_, false)) {}
    auto operator=(SseSlot&&) -> SseSlot& = delete;
    SseSlot(const SseSlot&) = delete;
    auto operator=(const SseSlot&) -> SseSlot& = delete;
    ~SseSlot() {
        if (owns_) {
            counter().fetch_sub(1);
        }
    }

private:
    SseSlot() = default;
    static auto counter() -> std::atomic<int>& {
        static std::atomic<int> live{0};
        return live;
    }
    bool owns_ = true;
};
} // namespace

} // namespace web::detail

namespace web {

auto ascii_lower(std::string_view s) -> std::string {
    return detail::lower_ascii(s);
}

// RFC 6455 §4.2.1: Connection is a token list that must include "upgrade".
auto is_ws_upgrade(const Request& req) -> bool {
    if (req.method != Method::GET || !detail::ascii_iequals(req.headers.get_view("upgrade"), "websocket")) {
        return false;
    }
    const std::string_view connection = req.headers.get_view("connection");
    bool has_upgrade_token = false;
    for (std::size_t pos = 0; pos <= connection.size();) {
        const std::size_t comma = connection.find(',', pos);
        const std::string_view raw =
            (comma == std::string_view::npos) ? connection.substr(pos) : connection.substr(pos, comma - pos);
        if (detail::ascii_iequals(detail::trim_sv(raw, " \t"), "upgrade")) {
            has_upgrade_token = true;
            break;
        }
        if (comma == std::string_view::npos) {
            break;
        }
        pos = comma + 1;
    }
    return has_upgrade_token && ws::valid_key(req.headers.get_view("sec-websocket-key"));
}

auto ws_origin_allowed(const Request& req) -> bool {
    const std::string_view origin = req.headers.get_view("origin");
    if (origin.empty()) {
        return true;
    }
    const auto scheme_end = origin.find("://");
    if (scheme_end == std::string_view::npos) {
        return false;
    }
    const std::string_view origin_host = origin.substr(scheme_end + 3);
    const std::string_view host = req.headers.get_view("host");
    return !host.empty() && detail::ascii_iequals(origin_host, host);
}

namespace detail {

namespace {

auto token_list_contains_ci(std::string_view header_val, std::string_view want_lower) noexcept -> bool {
    std::size_t pos = 0;
    while (pos <= header_val.size()) {
        const std::size_t comma = header_val.find(',', pos);
        const std::string_view raw_tok =
            (comma == std::string_view::npos) ? header_val.substr(pos) : header_val.substr(pos, comma - pos);
        const std::string_view tok = trim_sv(raw_tok, " \t");
        if (ascii_iequals(tok, want_lower)) {
            return true;
        }
        if (comma == std::string_view::npos) {
            break;
        }
        pos = comma + 1;
    }
    return false;
}

auto request_wants_keep_alive(const Request& req) noexcept -> bool {
    if (req.method != Method::POST && req.method != Method::PUT && req.method != Method::PATCH &&
        req.method != Method::DEL) {
        if (const auto cl = req.headers.find_view("content-length"); cl && *cl != "0") {
            return false;
        }
    }
    const std::string_view conn = req.headers.get_view("connection");
    if (req.http_version == "HTTP/1.1") {
        return !token_list_contains_ci(conn, "close");
    }
    if (req.http_version == "HTTP/1.0") {
        return token_list_contains_ci(conn, "keep-alive");
    }
    return false;
}

auto response_forces_close(const Response& resp) noexcept -> bool {
    const auto is_conn = [](std::string_view k) noexcept -> bool { return ascii_iequals(k, "connection"); };
    for (const auto& [k, v] : resp.headers.data) {
        if (is_conn(k) && token_list_contains_ci(v, "close")) {
            return true;
        }
    }
    for (std::size_t i = 0; i < resp.headers.few_count; ++i) {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-constant-array-index)
        if (is_conn(resp.headers.few[i].first) && token_list_contains_ci(resp.headers.few[i].second, "close")) {
            return true;
        }
    }
    for (const auto& [k, v] : resp.headers.views) {
        if (is_conn(k) && token_list_contains_ci(v, "close")) {
            return true;
        }
    }
    return false;
}

struct ParkedConn {
    int fd = -1;
    std::string peer;
    int req_num = 1;
    std::chrono::steady_clock::time_point deadline{};
};

class ReactorImpl {
public:
    static constexpr std::size_t kMaxParkedConns = 4096;

    ReactorImpl() : ev_fd_(reactor_create()) {}

    ~ReactorImpl() {
        if (ev_fd_ >= 0) {
            ::close(ev_fd_);
        }
        const std::scoped_lock lk(mu_);
        for (const auto& [fd, _] : parked_) {
            ::close(fd);
        }
        parked_.clear();
    }

    ReactorImpl(const ReactorImpl&) = delete;
    auto operator=(const ReactorImpl&) -> ReactorImpl& = delete;
    ReactorImpl(ReactorImpl&&) = delete;
    auto operator=(ReactorImpl&&) -> ReactorImpl& = delete;

    [[nodiscard]] auto valid() const noexcept -> bool {
        return ev_fd_ >= 0;
    }

    auto add_listener(int fd) const noexcept -> bool {
        return reactor_add_listener(ev_fd_, fd);
    }

    void park(ParkedConn conn) {
        const int fd = conn.fd;
        bool should_close = false;
        {
            const std::scoped_lock lk(mu_);
            if (parked_.size() >= kMaxParkedConns && !parked_.contains(fd)) {
                should_close = true;
            } else {
                parked_.insert_or_assign(fd, std::move(conn));
                if (!reactor_arm_oneshot(ev_fd_, fd)) {
                    parked_.erase(fd);
                    should_close = true;
                }
            }
        }
        if (should_close) {
            ::close(fd);
        }
    }

    auto take(int fd) -> std::optional<ParkedConn> {
        const std::scoped_lock lk(mu_);
        const auto it = parked_.find(fd);
        if (it == parked_.end()) {
            return std::nullopt;
        }
        ParkedConn out = std::move(it->second);
        parked_.erase(it);
        return out;
    }

    void sweep_expired(std::chrono::steady_clock::time_point now) {
        std::vector<int> expired;
        {
            const std::scoped_lock lk(mu_);
            for (auto it = parked_.begin(); it != parked_.end();) {
                if (it->second.deadline <= now) {
                    expired.push_back(it->first);
                    it = parked_.erase(it);
                } else {
                    ++it;
                }
            }
        }
        for (const int fd : expired) {
            ::close(fd);
        }
    }

    [[nodiscard]] auto fd() const noexcept -> int {
        return ev_fd_;
    }

private:
    int ev_fd_ = -1;
    std::mutex mu_;
    std::unordered_map<int, ParkedConn> parked_;
};

void serve_client_reactor(ParkedConn conn, const std::vector<Route>& all_routes, ReactorImpl& reactor) {
    std::string io_buf;
    while (conn.req_num <= KeepAliveReactor::kMaxKeepAliveReqs) {
        const bool allow_ka = (conn.req_num < KeepAliveReactor::kMaxKeepAliveReqs);
        if (!handle_client_request(conn.fd, all_routes, &conn.peer, io_buf, allow_ka)) {
            return;
        }
        ++conn.req_num;
        if (!io_buf.empty()) {
            continue;
        }
        conn.deadline = std::chrono::steady_clock::now() + std::chrono::seconds(KeepAliveReactor::kIdleTimeoutSec);
        reactor.park(std::move(conn));
        return;
    }
    ::close(conn.fd);
}

} // namespace

auto handle_client_request(int client_fd, const std::vector<Route>& all_routes, const std::string* pre_peer_ip,
                           std::string& io_buf, bool allow_keep_alive) -> bool {
    Context::current().reset();
    std::string leftover;
    Request req;
    try {
        req = parse_request(client_fd, &leftover, &io_buf);
    } catch (const std::exception& e) {
        revet::detail::report("Error parsing request", e.what());
        send_response(client_fd, Response{.body = "500 Internal Server Error", .status = status::internal_error});
        close(client_fd);
        return false;
    } catch (...) {
        revet::detail::report("Error parsing request: unknown exception");
        send_response(client_fd, Response{.body = "500 Internal Server Error", .status = status::internal_error});
        close(client_fd);
        return false;
    }
    if (req.path.path.empty()) {
        close(client_fd);
        return false;
    }
    req.peer_ip = (pre_peer_ip != nullptr) ? *pre_peer_ip : detail::peer_ip(client_fd);

    if (req.body_too_large) {
        const Response resp = detail::error_response(req, status::payload_too_large);
        send_response(client_fd, resp);
        close(client_fd);
        return false;
    }

    if (req.method == Method::UNKNOWN) {
        const Response resp = detail::error_response(req, status::not_implemented);
        send_response(client_fd, resp);
        close(client_fd);
        return false;
    }

    const bool want_ka = allow_keep_alive && request_wants_keep_alive(req);
    const bool as_received = !req.raw_path_.empty() && req.raw_path_ == std::string_view(req.path.path);
    const Route* it = as_received ? detail::find_route_with(all_routes, req.raw_path_, req.params,
                                                            detail::RouteIndex::Params::borrowed)
                                  : find_route(all_routes, req.path.path, req.params);

    if (it == nullptr) {
        Response resp = detail::error_response(req, status::not_found);
        const bool is_head = (req.method == Method::HEAD);
        const bool keep = want_ka && !response_forces_close(resp);
        detail::maybe_compress(req, resp, is_head);
        if (!send_response(client_fd, resp, is_head, keep) || !keep) {
            close(client_fd);
            return false;
        }
        io_buf = std::move(leftover);
        return true;
    }

    if (it->ws && is_ws_upgrade(req)) {
        if (req.http_version != "HTTP/1.1" || req.headers.get_view("host").empty() ||
            req.headers.has("content-length")) {
            send_response(client_fd, Response{.body = "Bad Request", .status = status::bad_request});
            close(client_fd);
            return false;
        }
        if (!ws_origin_allowed(req)) {
            send_response(client_fd, Response{.body = "Forbidden", .status = status::forbidden});
            close(client_fd);
            return false;
        }
        if (req.headers.get_view("sec-websocket-version") != "13") {
            Response resp = to_response(std::string("Unsupported WebSocket version"));
            resp.status = Status{.code = 426, .text = "Upgrade Required"};
            resp.headers.data["Sec-WebSocket-Version"] = "13";
            send_response(client_fd, resp);
            close(client_fd);
            return false;
        }
        auto slot = ws::Slot::acquire();
        if (!slot) {
            send_response(client_fd,
                          Response{.body = "Too many WebSocket connections", .status = status::service_unavailable});
            close(client_fd);
            return false;
        }
        try {
            const bool spawned = revet::background::spawn([client_fd, slot = std::move(*slot),
                                                           leftover = std::move(leftover), ws_fn = it->ws,
                                                           guards = it->guards,
                                                           req](const std::stop_token& stop) mutable -> void {
                std::shared_ptr<ws::Conn> conn;
                auto shutdown_fd = [client_fd] -> void { ::shutdown(client_fd, SHUT_RDWR); };
                std::optional<std::stop_callback<decltype(shutdown_fd)>> on_stop(std::in_place, stop, shutdown_fd);
                std::optional<Response> refused;
                std::string scoped_user;
                try {
                    refused = detail::sse_gate(req, guards, &scoped_user);
                } catch (const std::exception& e) {
                    revet::detail::report("WebSocket middleware error", e.what());
                    refused = to_response(std::string("500 Internal Server Error"));
                    refused->status = status::internal_error;
                } catch (...) {
                    revet::detail::report("WebSocket middleware error: unknown exception");
                    refused = to_response(std::string("500 Internal Server Error"));
                    refused->status = status::internal_error;
                }
                if (refused) {
                    send_response(client_fd, *refused);
                    on_stop.reset();
                    close(client_fd);
                    return;
                }
                Context::current().user = std::move(scoped_user);
                conn = ws::Conn::make(client_fd, std::move(slot));
                conn->prime(std::move(leftover));
                const auto deflate = ws::negotiate_deflate(req.headers.get("sec-websocket-extensions"));
                const std::string extensions =
                    deflate.enabled ? std::format("Sec-WebSocket-Extensions: {}\r\n", deflate.response) : "";
                const std::string handshake =
                    std::format("HTTP/1.1 101 Switching Protocols\r\n"
                                "Upgrade: websocket\r\n"
                                "Connection: Upgrade\r\n"
                                "Sec-WebSocket-Accept: {}\r\n"
                                "{}"
                                "\r\n",
                                ws::accept_key(req.headers.get("sec-websocket-key")), extensions);
                size_t sent = 0;
                while (sent < handshake.size()) {
                    const ssize_t n =
                        ::send(client_fd, std::string_view(handshake).substr(sent).data(), handshake.size() - sent, 0);
                    if (n < 0 && errno == EINTR) {
                        continue;
                    }
                    if (n <= 0) {
                        return;
                    }
                    sent += static_cast<size_t>(n);
                }
                try {
                    conn->set_deflate(deflate);
                    ws_fn(req, *conn);
                } catch (const std::exception& e) {
                    revet::detail::report("WebSocket handler error", e.what());
                } catch (...) {
                    revet::detail::report("WebSocket handler error: unknown exception");
                }
                conn->close();
            });
            if (!spawned) {
                close(client_fd);
            }
        } catch (const std::exception& e) {
            revet::detail::report("WebSocket thread", e.what());
            close(client_fd);
        } catch (...) {
            revet::detail::report("WebSocket thread: unknown exception");
            close(client_fd);
        }
        return false;
    }

    if (req.method == Method::GET && it->sse) {
        auto slot = detail::SseSlot::acquire();
        if (!slot) {
            send_response(client_fd,
                          Response{.body = "Too many SSE connections", .status = status::service_unavailable});
            close(client_fd);
            return false;
        }
        try {
            const bool spawned = revet::background::spawn([client_fd, slot = std::move(*slot), sse_fn = it->sse,
                                                           guards = it->guards, req](const std::stop_token& stop) -> void {
                (void)slot;
                struct FdCloser {
                    int fd;
                    explicit FdCloser(int f) noexcept : fd(f) {}
                    FdCloser(const FdCloser&) = delete;
                    auto operator=(const FdCloser&) -> FdCloser& = delete;
                    FdCloser(FdCloser&&) = delete;
                    auto operator=(FdCloser&&) -> FdCloser& = delete;
                    ~FdCloser() {
                        close(fd);
                    }
                };
                const FdCloser closer{client_fd};
                const std::stop_callback on_stop(stop, [client_fd] -> void { ::shutdown(client_fd, SHUT_RDWR); });
                std::optional<Response> refused;
                std::string scoped_user;
                try {
                    refused = detail::sse_gate(req, guards, &scoped_user);
                } catch (const std::exception& e) {
                    revet::detail::report("SSE middleware error", e.what());
                    refused = to_response(std::string("500 Internal Server Error"));
                    refused->status = status::internal_error;
                } catch (...) {
                    revet::detail::report("SSE middleware error: unknown exception");
                    refused = to_response(std::string("500 Internal Server Error"));
                    refused->status = status::internal_error;
                }
                if (refused) {
                    send_response(client_fd, *refused);
                } else {
                    Context::current().user = std::move(scoped_user);
                    const std::string_view sse_head = "HTTP/1.1 200 OK\r\n"
                                                      "Content-Type: text/event-stream\r\n"
                                                      "Cache-Control: no-cache\r\n"
                                                      "Connection: keep-alive\r\n"
                                                      "X-Accel-Buffering: no\r\n"
                                                      "\r\n";
                    send_all(client_fd, sse_head);
                    SSEWriter writer{.fd = client_fd};
                    try {
                        sse_fn(req, writer);
                    } catch (const std::exception& e) {
                        revet::detail::report("SSE handler error", e.what());
                    } catch (...) {
                        revet::detail::report("SSE handler error: unknown exception");
                    }
                }
            });
            if (!spawned) {
                close(client_fd);
            }
        } catch (const std::exception& e) {
            revet::detail::report("SSE thread", e.what());
            close(client_fd);
        } catch (...) {
            revet::detail::report("SSE thread: unknown exception");
            close(client_fd);
        }
        return false;
    }

    const bool is_head = (req.method == Method::HEAD);

    const AsyncHandler* async_h = nullptr;
    if ((req.method == Method::GET || is_head) && it->async_get) {
        async_h = &it->async_get;
    } else if (req.method == Method::POST && it->async_post) {
        async_h = &it->async_post;
    } else if (req.method == Method::PUT && it->async_put) {
        async_h = &it->async_put;
    } else if (req.method == Method::DEL && it->async_del) {
        async_h = &it->async_del;
    } else if (req.method == Method::PATCH && it->async_patch) {
        async_h = &it->async_patch;
    }

    if (async_h != nullptr) {
        const auto req_ptr = std::make_shared<const Request>(std::move(req));
        dispatch_async(req_ptr, *async_h, it->guards, [client_fd, req_ptr, is_head](Response resp) -> void {
            detail::maybe_compress(*req_ptr, resp, is_head);
            send_response(client_fd, resp, is_head, false);
            close(client_fd);
        });
        return false;
    }

    Response resp;
    try {
        if ((req.method == Method::GET || is_head) && it->get) {
            resp = dispatch(req, it->get, it->guards);
        } else if (req.method == Method::POST && it->post) {
            resp = dispatch(req, it->post, it->guards);
        } else if (req.method == Method::PUT && it->put) {
            resp = dispatch(req, it->put, it->guards);
        } else if (req.method == Method::DEL && it->del) {
            resp = dispatch(req, it->del, it->guards);
        } else if (req.method == Method::PATCH && it->patch) {
            resp = dispatch(req, it->patch, it->guards);
        } else {
            resp = detail::error_response(req, status::method_not_allowed);
        }
    } catch (const std::exception& e) {
        revet::detail::report("Error handling request", e.what());
        resp = detail::error_response(req, status::internal_error);
    } catch (...) {
        revet::detail::report("Error handling request: unknown exception");
        resp = detail::error_response(req, status::internal_error);
    }
    const bool keep = want_ka && !response_forces_close(resp);
    detail::maybe_compress(req, resp, is_head);
    if (!send_response(client_fd, resp, is_head, keep) || !keep) {
        close(client_fd);
        return false;
    }
    io_buf = std::move(leftover);
    return true;
}

} // namespace detail

void on_client(int client_fd, const std::vector<Route>& all_routes) {
    std::string io_buf;
    (void)detail::handle_client_request(client_fd, all_routes, nullptr, io_buf, false);
}

void listen(const std::vector<Route>& all_routes) {
    (void)std::signal(SIGPIPE, SIG_IGN);

    const auto& cfg = detail::server_config();
    if (crypto::key_required() && std::getenv("REVET_COOKIE_KEY") == nullptr) {
        throw StartupError("REVET_COOKIE_KEY is not set, and REVET_REQUIRE_COOKIE_KEY=1 forbids the hostname fallback",
                           1);
    }
    crypto::freeze_key();
    const unsigned hw = std::max(1U, std::thread::hardware_concurrency());
    const int rthreads = cfg.request_threads > 0 ? cfg.request_threads : static_cast<int>(hw);
    const int ithreads = cfg.io_threads > 0 ? cfg.io_threads : 4 * static_cast<int>(hw);

    {
        const std::scoped_lock lk(detail::pool_mutex());
        detail::request_pool() = std::make_unique<WorkerPool>(rthreads);
        detail::io_pool() = std::make_unique<WorkerPool>(ithreads);
    }

    detail::check_routes(all_routes);

    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory): never freed, see RoutePin
    detail::route_pin().store(
        new detail::RoutePin{.routes = &all_routes, .index = detail::shared_route_index(all_routes)},
        std::memory_order_release);
    struct Unpin {
        Unpin() = default;
        Unpin(const Unpin&) = delete;
        auto operator=(const Unpin&) -> Unpin& = delete;
        Unpin(Unpin&&) = delete;
        auto operator=(Unpin&&) -> Unpin& = delete;
        ~Unpin() {
            detail::route_pin().store(nullptr, std::memory_order_release);
        }
    } const unpin;

    const auto binds = cfg.binds.empty() ? std::vector<std::string>{""} : cfg.binds;
    std::vector<pollfd> listeners;
    listeners.reserve(binds.size());
    for (const std::string& address : binds) {
        const auto fd = detail::open_listener(address, cfg.port);
        if (!fd) {
            throw StartupError(fd.error(), 1);
        }
        listeners.push_back({.fd = *fd, .events = POLLIN, .revents = 0});
    }

    std::println("Server running on port {} at {} "
                 "(request-threads={}, io-threads={})",
                 cfg.port, cfg.binds.empty() ? std::string("every interface") : std::format("{}", cfg.binds), rthreads,
                 ithreads);

    detail::ReactorImpl reactor;
    if (!reactor.valid()) {
        throw StartupError(std::format("cannot create the event queue (kqueue/epoll): {}", std::strerror(errno)), 1);
    }
    std::vector<int> listener_fds;
    listener_fds.reserve(listeners.size());
    for (const auto& l : listeners) {
        (void)reactor.add_listener(l.fd);
        listener_fds.push_back(l.fd);
    }
    const auto is_listener = [&listener_fds](int fd) noexcept -> bool {
        return std::find(listener_fds.begin(), listener_fds.end(), fd) != listener_fds.end();
    };
    const auto accept_all = [&](int lfd) -> void {
        while (true) {
            sockaddr_storage peer_ss{};
            socklen_t peer_len = sizeof(peer_ss);
            // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
            const int client_fd = accept(lfd, reinterpret_cast<sockaddr*>(&peer_ss), &peer_len);
            if (client_fd < 0) {
                if (errno == EINTR || errno == ECONNABORTED) {
                    continue;
                }
                if (errno == EMFILE || errno == ENFILE) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
                }
                break;
            }
            // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg)
            (void)::fcntl(client_fd, F_SETFD, FD_CLOEXEC);
            // NOLINTBEGIN(cppcoreguidelines-pro-type-vararg,*-signed-bitwise): POSIX fcntl and its int flags
            if (const int fl = ::fcntl(client_fd, F_GETFL, 0); fl >= 0 && (fl & O_NONBLOCK) != 0) {
                (void)::fcntl(client_fd, F_SETFL, fl & ~O_NONBLOCK);
            }
            // NOLINTEND(cppcoreguidelines-pro-type-vararg,*-signed-bitwise)
            const int nodelay = 1;
            (void)setsockopt(client_fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
            const int timeout_sec = config::socket_timeout_sec();
            if (timeout_sec > 0) {
                timeval tv{.tv_sec = timeout_sec, .tv_usec = 0};
                setsockopt(client_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
                setsockopt(client_fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
            }
            const int init_timeout = timeout_sec > 0 ? timeout_sec : detail::KeepAliveReactor::kIdleTimeoutSec;
            reactor.park(detail::ParkedConn{
                .fd = client_fd,
                .peer = detail::format_sockaddr(peer_ss),
                .req_num = 1,
                .deadline = std::chrono::steady_clock::now() + std::chrono::seconds(init_timeout),
            });
        }
        (void)detail::reactor_rearm_listener(reactor.fd(), lfd);
    };

    std::mutex leader_mu;
    const auto event_loop = [&] -> void {
        std::array<detail::ReactorEvent, 1> events{};
        while (true) {
            {
                const std::scoped_lock leader(leader_mu);
                while (detail::reactor_wait(reactor.fd(), events.data(), events.size(), 1000) <= 0) {
                }
            }
            const auto& ev = events.front();
            if (is_listener(ev.fd)) {
                accept_all(ev.fd);
                continue;
            }
            auto conn = reactor.take(ev.fd);
            if (!conn) {
                continue;
            }
            if (ev.peer_closed_empty) {
                ::close(conn->fd);
                continue;
            }
            try {
                detail::serve_client_reactor(std::move(*conn), all_routes, reactor);
            } catch (const std::exception& e) {
                revet::detail::report("connection error", e.what());
            } catch (...) {
                revet::detail::report("connection error: unknown exception");
            }
        }
    };
    for (const int lfd : listener_fds) {
        // NOLINTBEGIN(cppcoreguidelines-pro-type-vararg,*-signed-bitwise): POSIX fcntl and its int flags
        if (const int fl = ::fcntl(lfd, F_GETFL, 0); fl >= 0) {
            (void)::fcntl(lfd, F_SETFL, fl | O_NONBLOCK);
        }
        // NOLINTEND(cppcoreguidelines-pro-type-vararg,*-signed-bitwise)
    }
    for (int i = 0; i < rthreads; ++i) {
        detail::request_pool()->submit(event_loop);
    }
    while (true) {
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
        reactor.sweep_expired(std::chrono::steady_clock::now());
    }
}

} // namespace web
