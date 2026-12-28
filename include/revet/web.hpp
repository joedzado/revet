#pragma once

#include "detail/timing.hpp"
#include "states.hpp"
#include "task.hpp"

#include <algorithm>
#include <any>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <flat_map>
#include <functional>
#include <memory>
#include <optional>
#include <shared_mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <typeindex>
#include <unordered_map>
#include <vector>

#ifndef REVET_NO_EXTERN_TEMPLATES
extern template class std::flat_map<std::string, std::string, std::less<>>;
#endif

namespace html {
struct Node;
} // namespace html

namespace web::ws {
class Conn;
} // namespace web::ws

namespace web::detail {
[[nodiscard]] inline auto trim_sv(std::string_view s, std::string_view chars = " \t\r\n") noexcept -> std::string_view {
    const std::size_t a = s.find_first_not_of(chars);
    if (a == std::string_view::npos) {
        return {};
    }
    return s.substr(a, s.find_last_not_of(chars) - a + 1);
}
[[nodiscard]] inline auto lower_ascii(std::string_view s) -> std::string {
    std::string out(s);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    return out;
}
constexpr auto ascii_iequals(std::string_view a, std::string_view b) noexcept -> bool {
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        const auto lower = [](char c) -> char { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; };
        if (lower(a[i]) != lower(b[i])) {
            return false;
        }
    }
    return true;
}
} // namespace web::detail

namespace web {

struct ServerConfig {
    int port = 8080;
    std::vector<std::string> binds; // IPv4 addresses. Empty → every interface.
    int request_threads = 0;        // 0 → hardware_concurrency()
    int io_threads = 0;             // 0 → 4 × hardware_concurrency()
};

namespace config {
// Whether Set-Cookie headers should include `Secure`. Off by default so
// localhost dev over plain HTTP works. Production deployments behind HTTPS
// should turn this on at startup (or set env REVET_FORCE_SECURE_COOKIES=1).
auto secure_cookies_flag() -> bool&;
inline auto secure_cookies() -> bool {
    return secure_cookies_flag();
}
inline void secure_cookies(bool enabled) {
    secure_cookies_flag() = enabled;
}

// Largest request body the server reads, in bytes. Bodies are buffered in memory, so this
// is a memory bound, not a feature limit. Default 64 MiB. Sources, each overriding the one
// before: revet.toml `max_body = "256MB"`, env REVET_MAX_BODY, --max-body; app code calling
// max_body_bytes(n) after web::init overrides all of them.
inline constexpr size_t DEFAULT_MAX_BODY_BYTES = 64UL * 1024UL * 1024UL;
inline auto max_body_bytes_ref() -> size_t& {
    static size_t bytes = DEFAULT_MAX_BODY_BYTES;
    return bytes;
}
inline auto max_body_bytes() -> size_t {
    return max_body_bytes_ref();
}
inline void max_body_bytes(size_t bytes) {
    max_body_bytes_ref() = bytes;
}

// Fields and files taken from one form. Each costs memory (and a file each a temporary file) whatever its size,
// so the body limit alone does not bound them. A form with more is answered 413.
inline constexpr size_t k_max_form_fields = 10'000;
inline constexpr size_t k_max_form_files = 32;

// Memory the file cache may hold, in bytes. serve_file keeps compressible files it has read,
// with their gzip form, so a repeat request skips the read and the compression. Default
// 64 MiB; 0 turns the cache off.
inline auto file_cache_bytes_ref() -> std::atomic<size_t>& {
    static std::atomic<size_t> bytes{64UL * 1024UL * 1024UL};
    return bytes;
}
inline auto file_cache_bytes() -> size_t {
    return file_cache_bytes_ref().load(std::memory_order_relaxed);
}
inline void file_cache_bytes(size_t bytes) {
    file_cache_bytes_ref().store(bytes, std::memory_order_relaxed);
}

// Where the app keeps its files. Priority: --data-dir, REVET_DATA_DIR, revet.toml `data_dir`, "data".
inline auto data_dir_ref() -> std::filesystem::path& {
    static std::filesystem::path dir = "data";
    return dir;
}
inline void data_dir(std::filesystem::path dir) {
    data_dir_ref() = std::move(dir);
}

// Per-socket read/write timeout (SO_RCVTIMEO / SO_SNDTIMEO) applied to accepted clients.
// Bounds slowloris clients that stall mid-header or mid-body. Default 30s.
inline constexpr int DEFAULT_SOCKET_TIMEOUT_SEC = 30;
inline auto socket_timeout_sec_ref() -> int& {
    static int secs = DEFAULT_SOCKET_TIMEOUT_SEC;
    return secs;
}
inline auto socket_timeout_sec() -> int {
    return socket_timeout_sec_ref();
}
inline void socket_timeout_sec(int secs) {
    socket_timeout_sec_ref() = secs;
}
} // namespace config

// The app's data directory (see config::data_dir_ref), e.g. web::data_dir() / "snapshots".
inline auto data_dir() -> const std::filesystem::path& {
    return config::data_dir_ref();
}

// A whole file as text; nullopt if it can't be opened.
auto read_text(const std::filesystem::path& path) -> std::optional<std::string>;

namespace detail {
inline auto server_config() -> ServerConfig& {
    static ServerConfig cfg;
    return cfg;
}
// "64MB", "512k", "1.5GiB", "1048576" → bytes. Units are binary (K = 1024). Empty on bad input.
auto parse_size(std::string_view text) -> std::optional<size_t>;
// "127.0.0.1,192.168.64.1" → each address.
auto parse_binds(std::string_view text) -> std::vector<std::string>;
} // namespace detail

// The server cannot start: a bad command-line value, a missing key, a port it cannot bind.
// main reports what() and exits with exit_code, so a supervisor sees the failure and retries.
struct StartupError : std::runtime_error {
    StartupError(const std::string& what, int code) : std::runtime_error(what), exit_code(code) {}
    int exit_code;
};

// Parses an integer CLI value in [lo, hi]; throws StartupError (exit code 2) on anything else.
auto parse_arg(std::string_view flag, std::string_view value, long long lo, long long hi) -> long long;
void init(int argc, char* const* argv);

struct Status {
    int code;
    std::string_view text;

    // NOLINTBEGIN(*-explicit-constructor): implicit on purpose, statuses and paths are used directly as values
    constexpr operator int() const {
        return code;
    }
    constexpr operator std::string_view() const {
        // NOLINTEND(*-explicit-constructor)
        return text;
    }
    [[nodiscard]] auto to_string() const -> std::string {
        std::string out = std::to_string(code);
        out.push_back(' ');
        out.append(text);
        return out;
    }
    constexpr auto operator==(const Status&) const -> bool = default;
    constexpr auto operator<(const Status& o) const -> bool {
        return code < o.code;
    }
};

namespace status {
// 2xx Success
constexpr Status ok = {.code = 200, .text = "OK"};
constexpr Status created = {.code = 201, .text = "Created"};
constexpr Status accepted = {.code = 202, .text = "Accepted"};
constexpr Status no_content = {.code = 204, .text = "No Content"};
constexpr Status partial_content = {.code = 206, .text = "Partial Content"};

// 3xx Redirection
constexpr Status moved_permanently = {.code = 301, .text = "Moved Permanently"};
constexpr Status found = {.code = 302, .text = "Found"};
constexpr Status see_other = {.code = 303, .text = "See Other"};
constexpr Status not_modified = {.code = 304, .text = "Not Modified"};
constexpr Status temporary_redirect = {.code = 307, .text = "Temporary Redirect"};
constexpr Status permanent_redirect = {.code = 308, .text = "Permanent Redirect"};

// 4xx Client Errors
constexpr Status bad_request = {.code = 400, .text = "Bad Request"};
constexpr Status unauthorized = {.code = 401, .text = "Unauthorized"};
constexpr Status payment_required = {.code = 402, .text = "Payment Required"};
constexpr Status forbidden = {.code = 403, .text = "Forbidden"};
constexpr Status not_found = {.code = 404, .text = "Not Found"};
constexpr Status method_not_allowed = {.code = 405, .text = "Method Not Allowed"};
constexpr Status not_acceptable = {.code = 406, .text = "Not Acceptable"};
constexpr Status conflict = {.code = 409, .text = "Conflict"};
constexpr Status gone = {.code = 410, .text = "Gone"};
constexpr Status unprocessable_entity = {.code = 422, .text = "Unprocessable Entity"};
constexpr Status payload_too_large = {.code = 413, .text = "Payload Too Large"};
constexpr Status too_many_requests = {.code = 429, .text = "Too Many Requests"};

// 5xx Server Errors
constexpr Status internal_error = {.code = 500, .text = "Internal Server Error"};
constexpr Status not_implemented = {.code = 501, .text = "Not Implemented"};
constexpr Status bad_gateway = {.code = 502, .text = "Bad Gateway"};
constexpr Status service_unavailable = {.code = 503, .text = "Service Unavailable"};
constexpr Status gateway_timeout = {.code = 504, .text = "Gateway Timeout"};
} // namespace status

struct ParamMap {
    std::flat_map<std::string, std::string, std::less<>> data;
    // Zero-copy sorted (key, value) views backed by Request::raw_buf_; checked when not overridden in `data`.
    std::vector<std::pair<std::string_view, std::string_view>> views;
    // Up to two more views held in place, so a route's parameters need no heap block. The router
    // fills them; checked after `data` and before `views`.
    std::array<std::pair<std::string_view, std::string_view>, 2> few{};
    std::uint8_t few_count = 0;

    // `views` and `few` point into the request's bytes and the route table, so a plain copy of the map
    // is only good while those live. owned() is a copy that holds its own strings, to keep past the
    // request (a background job, a cache). Lookups answer the same from it.
    [[nodiscard]] auto owned() const -> ParamMap {
        ParamMap out;
        out.data = data;
        for (std::size_t i = 0; i < few_count; ++i) {
            // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-constant-array-index): few_count <= few.size()
            out.data.try_emplace(std::string(few[i].first), few[i].second);
        }
        for (const auto& [k, v] : views) {
            out.data.try_emplace(std::string(k), v);
        }
        return out;
    }

    [[nodiscard]] auto find_view(std::string_view key) const noexcept -> std::optional<std::string_view> {
        if (!data.empty()) {
            if (const auto it = data.find(key); it != data.end()) {
                return std::string_view(it->second);
            }
        }
        for (std::size_t i = 0; i < few_count; ++i) {
            // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-constant-array-index): few_count <= few.size()
            if (few[i].first == key) {
                return few[i].second; // NOLINT(cppcoreguidelines-pro-bounds-constant-array-index)
            }
        }
        if (!views.empty()) {
            const auto it = std::lower_bound(
                views.begin(), views.end(), key,
                [](const auto& kv, std::string_view k) noexcept -> bool { return kv.first < k; });
            if (it != views.end() && it->first == key) {
                return it->second;
            }
        }
        return std::nullopt;
    }

    [[nodiscard]] auto get_view(std::string_view key, std::string_view fallback = "") const -> std::string_view {
        return find_view(key).value_or(fallback);
    }
    [[nodiscard]] auto get(std::string_view key, std::string_view fallback = "") const -> std::string {
        return std::string(get_view(key, fallback));
    }
    // Typed read: the fallback's type picks the result, e.g. req.query.get("page", 1) -> int.
    // Missing, empty, or unparseable values (including trailing junk like "12abc") give the fallback;
    // nothing throws. Bools accept 1/true/on/yes and 0/false/off/no.
    template<typename T>
        requires std::is_arithmetic_v<T>
    [[nodiscard]] auto get(std::string_view key, T fallback) const -> T {
        return as<T>(key).value_or(fallback);
    }
    // The value parsed as T, or nullopt if missing or unparseable.
    template<typename T>
        requires std::is_arithmetic_v<T>
    [[nodiscard]] auto as(std::string_view key) const -> std::optional<T> {
        const auto found = find_view(key);
        if (!found) {
            return std::nullopt;
        }
        // NOLINTNEXTLINE(misc-const-correctness): the numeric branch strips a leading '+'
        std::string_view v = detail::trim_sv(*found, " \t");
        if (v.empty()) {
            return std::nullopt;
        }
        if constexpr (std::is_same_v<T, bool>) {
            if (v == "1" || v == "true" || v == "on" || v == "yes") {
                return true;
            }
            if (v == "0" || v == "false" || v == "off" || v == "no") {
                return false;
            }
            return std::nullopt;
        } else {
            if (v.front() == '+') {
                v.remove_prefix(1);
            }
            T out{};
            const auto [ptr, ec] = std::from_chars(std::to_address(v.begin()), std::to_address(v.end()), out);
            if (ec != std::errc{} || ptr != std::to_address(v.end())) {
                return std::nullopt;
            }
            if constexpr (std::is_floating_point_v<T>) {
                if (!std::isfinite(out)) {
                    return std::nullopt;
                }
            }
            return out;
        }
    }
    [[nodiscard]] auto has(std::string_view key) const -> bool {
        return find_view(key).has_value();
    }
    [[nodiscard]] auto is(std::string_view key, std::string_view val) const -> bool {
        return get_view(key) == val;
    }
    [[nodiscard]] auto is(std::string_view key) const -> bool {
        return !get_view(key).empty();
    }
    // NOTE: inserts a default-constructed string if key is absent
    auto operator[](std::string_view key) -> std::string& {
        if (const auto it = data.find(key); it != data.end()) {
            return it->second;
        }
        if (const auto v = find_view(key)) {
            return data.emplace(std::string(key), std::string(*v)).first->second;
        }
        return data[std::string(key)];
    }
};

struct CookieJar : ParamMap {
    static constexpr std::string_view prefix = web::states::cookie_prefix;

    template<typename T>
    auto operator+=(const T& val) -> CookieJar& {
        data[std::string(prefix).append(web::states::Traits<T>::name)] = web::states::pack(val);
        return *this;
    }

    template<typename T>
    auto clear() -> CookieJar& {
        data[std::string(prefix).append(web::states::Traits<T>::name)] = "";
        return *this;
    }
};

enum class Method : std::uint8_t {
    GET,
    POST,
    PUT,
    DEL,
    PATCH,
    HEAD,
    OPTIONS,
    UNKNOWN
}; // DEL = DELETE (reserved keyword)

constexpr auto to_string(Method m) -> std::string_view {
    switch (m) {
        case Method::GET:
            return "GET";
        case Method::POST:
            return "POST";
        case Method::PUT:
            return "PUT";
        case Method::DEL:
            return "DELETE";
        case Method::PATCH:
            return "PATCH";
        case Method::HEAD:
            return "HEAD";
        case Method::OPTIONS:
            return "OPTIONS";
        case Method::UNKNOWN:
            return "UNKNOWN";
    }
    return "";
}

struct Url {
    std::string path;
    Url() = default;
    // NOLINTBEGIN(*-explicit-constructor): implicit on purpose, statuses and paths are used directly as values
    Url(const char* p) : path(p) {}
    Url(std::string p) : path(std::move(p)) {}
    operator std::string_view() const {
        // NOLINTEND(*-explicit-constructor)
        return path;
    }
};

enum class FileType : std::uint8_t { jpeg, png, gif, webp, pdf, zip, unknown };

struct UploadedFile {
    std::string field_name;
    std::string filename;     // sanitized basename
    std::string content_type; // from multipart header (untrusted)
    FileType detected_type = FileType::unknown;
    std::filesystem::path path;          // current location; updated by validation middleware
    std::filesystem::path validated_dir; // target dir; set by parser from upload config
};

namespace detail {
struct TempDirGuard {
    std::filesystem::path path;
    TempDirGuard() = default;
    explicit TempDirGuard(std::filesystem::path p) : path(std::move(p)) {}
    TempDirGuard(const TempDirGuard&) = delete;
    auto operator=(const TempDirGuard&) -> TempDirGuard& = delete;
    TempDirGuard(TempDirGuard&&) = delete;
    auto operator=(TempDirGuard&&) -> TempDirGuard& = delete;
    ~TempDirGuard() {
        if (!path.empty()) {
            std::error_code ec;
            std::filesystem::remove_all(path, ec);
        }
    }
};

template<typename T>
struct StateKey {};

template<typename T>
struct FlashKey {};

template<typename T>
struct PrincipalKey {};
} // namespace detail

struct Request {
    Method method = Method::GET;
    std::string http_version;
    Url path;
    ParamMap query;
    ParamMap form;
    ParamMap headers;
    ParamMap cookies;
    ParamMap params;
    std::shared_ptr<std::string> raw_buf_;   // backs zero-copy string_views in headers/cookies/query
    std::string_view raw_path_;              // the path as received, in raw_buf_; route params point into it
    mutable std::vector<UploadedFile> files; // populated at parse time; updated by upload guards
    bool body_too_large = false;
    std::string raw_body; // populated for Content-Type: application/json bodies (POST, PUT, PATCH, DELETE)
    std::string peer_ip; // socket peer address (IPv4/IPv6 text); empty when unknown. Not the end client behind a proxy.
    mutable std::string csrf_token; // populated by csrf::middleware so async handlers can read freshly minted tokens
    std::shared_ptr<detail::TempDirGuard> upload_tmp_guard; // owns upload tmp dir for the request's full lifetime
};

namespace detail {
struct CachedFile;
} // namespace detail

struct Response {
    std::string body;
    std::string location;
    CookieJar cookies;
    ParamMap headers;
    std::string content_type = "text/html; charset=utf-8";
    Status status = status::ok;

    template<typename T>
    auto state(const T& val) -> Response&;
    template<typename T>
    auto flash(const T& val) -> Response&;

    // Without this, cookies set by this response last until the browser closes.
    std::optional<long> cookie_max_age;
    auto keep_cookies_for(std::chrono::seconds age) -> Response& {
        cookie_max_age = age.count();
        return *this;
    }

    // Set by serve_file for a file it keeps in its cache: the file, with its gzip form. Its bytes are
    // sent from the cache, not copied into `body`, which stays empty: read them with payload(). To
    // change the file before it is sent, copy it first (`r.body = r.payload();`), then edit `body`.
    // A non-empty body is sent instead of the file; to send nothing, reset cached_file too. A status
    // that has no body (1xx, 204, 304) never sends the file.
    std::shared_ptr<const detail::CachedFile> cached_file;
    // Set by the server after every handler and middleware has run: send the file's gzip form.
    bool send_cached_gzip = false;

    // The bytes that go on the wire after the headers.
    [[nodiscard]] inline auto payload() const noexcept -> std::string_view;
};

struct Context {
    std::flat_map<std::type_index, std::any> states;
    std::vector<UploadedFile> files;
    std::string user;
    static auto current() -> Context& {
        thread_local Context ctx;
        return ctx;
    }
    // Drops everything a previous request left on this thread.
    // Upload temp directories are owned by Request::upload_tmp_guard so async handlers
    // that outlive this thread's turn keep their files until completion.
    void reset();
};

template<typename T>
struct State {
    std::optional<T> data;
    explicit operator bool() const {
        return data.has_value();
    }
    auto operator->() const -> const T* {
        return &data.value();
    }
    auto operator*() const -> const T& {
        return data.value();
    }
    auto operator->() -> T* {
        return &data.value();
    }
    auto operator*() -> T& {
        return data.value();
    }

    static void set(State<T> val) {
        Context::current().states[std::type_index(typeid(detail::StateKey<T>))] = std::move(val);
    }

    static auto current() -> State<T> {
        auto& ctx = Context::current();
        if (const auto it = ctx.states.find(std::type_index(typeid(detail::StateKey<T>))); it != ctx.states.end()) {
            if (const auto* p = std::any_cast<State<T>>(&it->second)) {
                return *p;
            }
        }
        if (const auto it = ctx.states.find(std::type_index(typeid(T))); it != ctx.states.end()) {
            if (const auto* p = std::any_cast<State<T>>(&it->second)) {
                return *p;
            }
        }
        return {std::nullopt};
    }
};

template<typename T>
struct Flash {
    std::optional<T> data;
    explicit operator bool() const {
        return data.has_value();
    }
    auto operator->() const -> const T* {
        return &data.value();
    }
    auto operator*() const -> const T& {
        return data.value();
    }
    auto operator->() -> T* {
        return &data.value();
    }
    auto operator*() -> T& {
        return data.value();
    }

    static void set(Flash<T> val) {
        Context::current().states[std::type_index(typeid(detail::FlashKey<T>))] = std::move(val);
    }

    static auto current() -> Flash<T> {
        auto& ctx = Context::current();
        if (const auto it = ctx.states.find(std::type_index(typeid(detail::FlashKey<T>))); it != ctx.states.end()) {
            if (const auto* p = std::any_cast<Flash<T>>(&it->second)) {
                return *p;
            }
        }
        if (const auto it = ctx.states.find(std::type_index(typeid(T))); it != ctx.states.end()) {
            if (const auto* p = std::any_cast<Flash<T>>(&it->second)) {
                return *p;
            }
        }
        return {std::nullopt};
    }
};

// ── Static file serving ───────────────────────────────────────────────────────

namespace detail {
auto public_root() -> std::filesystem::path&;
auto mime_for(std::string_view path) -> std::string_view;
auto canonical_root() -> const std::string&;
auto resolve_through_links(std::string_view path) -> std::filesystem::path;
auto resolve_path(std::string_view path) -> std::filesystem::path;
auto gzip_compress(std::string_view input) -> std::optional<std::string>;
auto is_compressible_mime(std::string_view ct) -> bool;

// A compressible file as it was on disk, and its gzip form (empty when gzip does not shrink it).
struct CachedFile {
    std::uintmax_t size = 0;
    std::int64_t mtime_ticks = 0;
    std::string raw;
    std::string gzipped;
};

} // namespace detail

inline auto Response::payload() const noexcept -> std::string_view {
    const bool may_have_body = status.code >= 200 && status.code != 204 && status.code != 304;
    if (cached_file && body.empty() && may_have_body) {
        return send_cached_gzip ? std::string_view(cached_file->gzipped) : std::string_view(cached_file->raw);
    }
    return body;
}

namespace detail {

// Files serve_file has read, by path. An entry answers only for the size and modification
// time it was read at, the same pair the ETag is made of, so a changed file is read again.
class FileCache {
public:
    static constexpr std::size_t k_min_file = 1024; // smaller responses are not compressed
    static constexpr std::size_t k_max_file = 1024UL * 1024UL;

    static auto instance() -> FileCache&;
    [[nodiscard]] auto find(const std::string& path, std::uintmax_t size, std::int64_t mtime_ticks)
        -> std::shared_ptr<const CachedFile>;
    [[nodiscard]] auto store(const std::string& path, std::uintmax_t size, std::int64_t mtime_ticks, std::string& raw)
        -> std::shared_ptr<const CachedFile>;
    void clear();

private:
    struct Entry {
        Entry(std::shared_ptr<const CachedFile> f, std::uint64_t now) noexcept : file(std::move(f)), used(now) {}
        std::shared_ptr<const CachedFile> file;
        std::atomic<std::uint64_t> used;
    };
    static auto cost_of(const CachedFile& f) noexcept -> std::size_t {
        return f.raw.size() + f.gzipped.size();
    }

    using Map = std::unordered_map<std::string, Entry>;
    std::shared_mutex mu_;
    Map files_;
    std::atomic<std::uint64_t> clock_{0};
    std::size_t bytes_ = 0;
};

} // namespace detail

// Bounded cache of rendered dynamic responses (raw + pre-gzipped + weak ETag), keyed by
// (key, stamp). On a hit, returns a zero-copy Response backed by CachedFile (or 304 Not Modified
// when If-None-Match matches) with zero re-render and zero re-gzip.
class PageCache {
public:
    static constexpr std::size_t k_default_max_bytes = 8UL * 1024UL * 1024UL;

    explicit PageCache(std::size_t max_bytes = k_default_max_bytes) noexcept : max_bytes_(max_bytes) {}

    template<typename Fn>
    [[nodiscard]] auto get_or_render(const Request& req, std::string_view key, std::uint64_t stamp,
                                     std::string_view content_type, Fn&& render) -> Response {
        const std::string_view inm = req.headers.get_view("if-none-match");
        if (auto hit = find(key, stamp)) {
            return make_response(std::move(hit->file), hit->etag, content_type, inm);
        }
        std::string raw = std::forward<Fn>(render)();
        std::string etag = compute_etag(raw);
        if (auto stored = store(key, stamp, raw, etag)) {
            return make_response(std::move(stored), etag, content_type, inm);
        }
        if (!inm.empty() && (inm == etag || inm == "*")) {
            Response r;
            r.status = status::not_modified;
            r.content_type = std::string(content_type);
            r.headers["ETag"] = std::move(etag);
            return r;
        }
        Response r;
        r.body = std::move(raw);
        r.content_type = std::string(content_type);
        r.headers["ETag"] = std::move(etag);
        return r;
    }

    void clear();
    [[nodiscard]] auto bytes() const noexcept -> std::size_t;
    [[nodiscard]] auto entries() const noexcept -> std::size_t;

private:
    struct CachedPage {
        std::uint64_t stamp = 0;
        std::string etag;
        std::shared_ptr<const detail::CachedFile> file;
    };
    struct Slot {
        Slot(std::shared_ptr<const CachedPage> p, std::uint64_t now) noexcept : page(std::move(p)), used(now) {}
        std::shared_ptr<const CachedPage> page;
        std::atomic<std::uint64_t> used;
    };
    struct StringHash {
        using is_transparent = void;
        auto operator()(std::string_view sv) const noexcept -> std::size_t {
            return std::hash<std::string_view>{}(sv);
        }
    };
    using Map = std::unordered_map<std::string, Slot, StringHash, std::equal_to<>>;

    static auto cost_of(const CachedPage& p) noexcept -> std::size_t {
        return p.file ? (p.file->raw.size() + p.file->gzipped.size()) : 0;
    }

    static auto compute_etag(std::string_view body) -> std::string;
    static auto make_response(std::shared_ptr<const detail::CachedFile> file, std::string_view etag,
                              std::string_view content_type, std::string_view inm) -> Response;
    [[nodiscard]] auto find(std::string_view key, std::uint64_t stamp) -> std::shared_ptr<const CachedPage>;
    [[nodiscard]] auto store(std::string_view key, std::uint64_t stamp, std::string& raw, const std::string& etag)
        -> std::shared_ptr<const detail::CachedFile>;

    std::size_t max_bytes_;
    mutable std::shared_mutex mu_;
    Map entries_;
    std::atomic<std::uint64_t> clock_{0};
    std::size_t bytes_ = 0;
};

namespace detail {

auto read_file(const std::filesystem::path& full_path, std::string_view content_type,
               std::string_view if_none_match = {}) -> Response;
auto has_header_ci(const ParamMap& headers, std::string_view key) -> bool;
auto accepts_gzip(std::string_view ae) noexcept -> bool;
void maybe_compress(const Request& req, Response& resp, bool is_head = false);

struct CachedEmbeddedAsset {
    std::size_t raw_size = 0;
    std::string etag;
    std::string gzipped;
};

// Fast 64-bit non-cryptographic hash for embedded asset ETags (ARMv8 HW CRC32 or 64-bit mix).
auto etag_hash(std::string_view s) noexcept -> std::uint64_t;
auto get_cached_embedded_asset(std::string_view raw) -> const CachedEmbeddedAsset&;

// ── Upload helpers ────────────────────────────────────────────────────────
auto read_magic(const std::filesystem::path& p) -> std::array<unsigned char, 12>;
auto detect_type(const std::filesystem::path& p) -> FileType;
auto sanitize_filename(std::string_view name) -> std::string;

// A form has more fields or files than the server takes. The request is answered 413.
struct TooManyFields : std::runtime_error {
    TooManyFields() : std::runtime_error("too many form fields or files") {}
};

auto make_upload_tmp() -> std::filesystem::path;
auto parse_multipart(std::string_view body, std::string_view boundary, const std::filesystem::path& incoming_dir,
                     ParamMap& form_out) -> std::vector<UploadedFile>;

} // namespace detail

void set_public_root(std::filesystem::path root);

// ── Helpers ───────────────────────────────────────────────────────────────────

auto serve_file(std::string_view path) -> Response;
auto serve_file(std::string_view path, std::string_view content_type) -> Response;
auto serve_file(const Request& req, std::string_view path) -> Response;
auto serve_file(const Request& req, std::string_view path, std::string_view content_type) -> Response;

// Serves an embedded compile-time asset (htmx.js, optimistic.js, app scripts, app CSS) with
// one-time pre-computed gzip compression and ETag/304 revalidation.
auto serve_static_asset(const Request& req, std::string_view raw_body, std::string_view content_type,
                        std::string_view cache_control) -> Response;

inline auto redirect(std::string_view loc, Status status = status::see_other) -> Response {
    return {.body = {}, .location = std::string(loc), .cookies = {}, .status = status};
}

auto redirect_safe(std::string_view loc) -> Response;
auto back(const Request& req) -> Response;

inline auto to_response(std::string s) -> Response {
    return {.body = std::move(s), .location = {}, .cookies = {}, .status = status::ok};
}

auto to_response(html::Node n) -> Response;

template<typename T>
inline auto to_response(T&& val) -> Response {
    if constexpr (std::is_same_v<std::decay_t<T>, Response>) {
        return std::forward<T>(val);
    } else {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-array-to-pointer-decay,hicpp-no-array-decay)
        return to_response(std::string(std::forward<T>(val)));
    }
}

// Zero-allocation single-pass route matcher (only allocates ParamMap entries when all segments match).
auto match_route(std::string_view pattern, std::string_view path, ParamMap& out) -> bool;
void sort_dedup_views(std::vector<std::pair<std::string_view, std::string_view>>& v);
void parse_params_views_into(std::string_view s, ParamMap& out, char pair_sep = '&', bool url_decode = true);
auto parse_params_into(std::string_view s, ParamMap& out, char pair_sep = '&', bool url_decode = true) -> bool;
auto parse_params(std::string_view s, char pair_sep = '&', bool url_decode = true) -> ParamMap;

namespace detail {
auto peer_ip(int fd) -> std::string;
auto has_crlf_or_nul(std::string_view s) noexcept -> bool;
void append_strip_crlf(std::string& out, std::string_view s);
auto strip_crlf(std::string_view s) -> std::string;
auto is_header_tchar(char c) noexcept -> bool;
auto is_header_tchar_all(std::string_view s) noexcept -> bool;
} // namespace detail

// `leftover`, when given, receives any bytes read past the current HTTP message (used by WebSocket upgrades
// and HTTP/1.1 keep-alive pipelining). `prefetched`, when non-null, seeds initial bytes already read on a
// keep-alive socket.
auto send_all(int fd, std::string_view data) -> bool;
auto parse_request(int fd, std::string* leftover = nullptr, std::string* prefetched = nullptr) -> Request;

// Keep-alive limits: the reactor enforces them and every keep-alive response advertises them
// (test_keepalive_header checks the two agree).
inline constexpr int kKeepAliveMaxRequests = 1000;
inline constexpr int kKeepAliveIdleSec = 15;
inline constexpr std::string_view kKeepAliveHeaders =
    "\r\nConnection: keep-alive\r\nKeep-Alive: timeout=15, max=1000\r\n";

// False when not everything was sent. The connection must then be closed: the client would take the next response
// for the rest of this body.
auto send_response(int fd, const Response& resp, bool head_only = false, bool keep_alive = false) -> bool;

struct SSEWriter {
    int fd;

    void send(std::string_view data, std::string_view event = {}, std::string_view id = {}) const;
    void comment(std::string_view text = {}) const;
    [[nodiscard]] auto alive() const -> bool;
};

using Handler = std::function<Response(const Request&)>;
using AsyncHandler = std::function<Task<Response>(const Request&)>;
using SSEHandler = std::function<void(const Request&, SSEWriter&)>;
using WSHandler = std::function<void(const Request&, ws::Conn&)>;
using Next = std::function<Response()>;
using Middleware = std::function<Response(const Request&, const Next&)>;

// ── Server-Timing (W3C) ───────────────────────────────────────────────────────
auto server_timing_middleware() -> Middleware;

// ── Weak ETag / 304 for dynamic HTML pages ────────────────────────────────────
auto page_etag_middleware() -> Middleware;

auto error_handlers() -> std::flat_map<int, Handler>&;
void on_error(Status status, Handler h);

using ErrorPage = std::function<Response(const Request&, Status, std::string_view message)>;
auto error_page_renderer() -> ErrorPage&;
void on_error_page(ErrorPage f);

auto error_page(const Request& req, Status s, std::string_view message = {}) -> Response;
auto bad_request(const Request& req, std::string_view message = {}) -> Response;
auto not_found(const Request& req, std::string_view message = {}) -> Response;
auto forbidden(const Request& req, std::string_view message = {}) -> Response;

namespace detail {
auto error_handler_for(Status s) -> Handler;
} // namespace detail

auto middlewares() -> std::vector<Middleware>&;
void use(Middleware mw);
void clear_middlewares();

auto dispatch(const Request& req, const Handler& handler, const std::vector<Middleware>& guards = {}) -> Response;

namespace detail {
auto error_response(const Request& req, Status s) -> Response;
auto internal_error_response(const Request& req) -> Response;
auto run_async_handler(std::shared_ptr<const Request> req, AsyncHandler handler, Response from_pipeline)
    -> Task<Response>;
} // namespace detail

void dispatch_async(std::shared_ptr<const Request> req, const AsyncHandler& handler,
                    const std::vector<Middleware>& guards, std::function<void(const Response&)> done);

struct Route {
    std::string path;
    Handler get;
    Handler post;
    Handler put;
    Handler del;
    Handler patch;
    SSEHandler sse;
    AsyncHandler async_get;
    AsyncHandler async_post;
    AsyncHandler async_put;
    AsyncHandler async_del;
    AsyncHandler async_patch;
    std::vector<Middleware> guards;
    WSHandler ws;
};

namespace detail {

void check_routes(const std::vector<Route>& routes);
void register_static_css_route(std::vector<Route>& out);

struct CompiledParamRoute {
    std::size_t route_index = 0;
    std::size_t literal_count = 0;
    std::vector<std::pair<std::uint8_t, std::string_view>> literals;
    std::vector<std::pair<std::uint8_t, std::string_view>> params;
};

class RouteIndex {
public:
    static constexpr std::size_t kMaxInlineSegs = 16;

    explicit RouteIndex(const std::vector<Route>& routes);

    [[nodiscard]] auto matches_source(const std::vector<Route>& routes) const noexcept -> bool {
        return routes.size() == count_ && signature_of(routes) == sig_;
    }

    enum class Params : std::uint8_t { borrowed, owned };

    [[nodiscard]] auto find(const std::vector<Route>& routes, std::string_view path, ParamMap& out_params,
                            Params mode = Params::owned) const -> const Route*;

    static void forget_borrowed(ParamMap& out_params) noexcept {
        out_params.few_count = 0;
        out_params.data.clear();
        out_params.views.clear();
    }

    [[gnu::noinline]] auto find_param(const std::vector<Route>& routes, std::string_view path, ParamMap& out_params,
                                      Params mode) const -> const Route*;

    static auto signature_of(const std::vector<Route>& routes) noexcept -> std::uint64_t;

private:
    std::size_t count_ = 0;
    std::uint64_t sig_ = 0;
    bool has_param_routes_ = false;
    struct StaticSlot {
        std::uint64_t hash = 0;
        std::string_view path;
        std::size_t route = k_no_route;
    };
    static constexpr std::size_t k_no_route = static_cast<std::size_t>(-1);

    [[nodiscard]] auto static_find(std::string_view path) const noexcept -> std::size_t;
    void static_insert(std::string_view path, std::size_t route) noexcept;

    std::vector<StaticSlot> static_slots_;
    struct Filter {
        static constexpr std::size_t k_none = static_cast<std::size_t>(-1);
        static constexpr std::size_t k_min_routes = 8;
        struct Group {
            std::uint64_t hash = 0;
            std::string_view literal;
            std::uint32_t begin = 0;
            std::uint32_t end = 0;
        };
        std::size_t seg = k_none;
        std::vector<Group> groups;
        std::vector<std::uint32_t> routes;
        std::uint32_t wild_begin = 0;

        static auto hash_of(std::string_view s) noexcept -> std::uint64_t {
            return std::hash<std::string_view>{}(s);
        }
        [[nodiscard]] auto find(std::string_view literal) const noexcept -> Group;
    };

    static void build_filter(const std::vector<CompiledParamRoute>& bucket, Filter& out, std::size_t depth);

    std::array<std::vector<CompiledParamRoute>, kMaxInlineSegs> by_depth_;
    std::array<Filter, kMaxInlineSegs> filters_;
    std::vector<CompiledParamRoute> overflow_routes_;
};

struct RoutePin {
    const std::vector<Route>* routes = nullptr;
    std::shared_ptr<const RouteIndex> index;
};
auto route_pin() -> std::atomic<const RoutePin*>&;
auto shared_route_index(const std::vector<Route>& all_routes) -> std::shared_ptr<const RouteIndex>;
auto find_route_with(const std::vector<Route>& all_routes, std::string_view path, ParamMap& out_params,
                     RouteIndex::Params mode) -> const Route*;

} // namespace detail

auto find_route(const std::vector<Route>& all_routes, std::string_view path, ParamMap& out_params) -> const Route*;

namespace detail {
auto open_listener(const std::string& address, int port) -> std::expected<int, std::string>;
auto sse_gate(const Request& req, const std::vector<Middleware>& guards, std::string* out_user = nullptr)
    -> std::optional<Response>;
struct KeepAliveReactor {
    static constexpr int kMaxKeepAliveReqs = kKeepAliveMaxRequests;
    static constexpr int kIdleTimeoutSec = kKeepAliveIdleSec;
};
auto handle_client_request(int client_fd, const std::vector<Route>& all_routes, const std::string* pre_peer_ip,
                           std::string& io_buf, bool allow_keep_alive) -> bool;
} // namespace detail

auto ascii_lower(std::string_view s) -> std::string;
auto is_ws_upgrade(const Request& req) -> bool;
auto ws_origin_allowed(const Request& req) -> bool;
void on_client(int client_fd, const std::vector<Route>& all_routes);
void listen(const std::vector<Route>& all_routes);

template<typename T>
inline auto Response::state(const T& val) -> Response& {
    cookies += val;
    return *this;
}

template<typename T>
inline auto Response::flash(const T& val) -> Response& {
    return state(val);
}

} // namespace web

namespace web::states {
// A route guard that lets the request through when the T state cookie is present, else answers
// `otherwise`: route_guards() { return {web::states::require<Session>(web::redirect(urls::login))}; }
template<typename T>
auto require(Response otherwise) -> Middleware {
    return [otherwise = std::move(otherwise)](const Request& req, const Next& next) -> Response {
        return has<T>(req.cookies) ? next() : otherwise;
    };
}
} // namespace web::states

namespace web::api {
// JSON error response — {"error":"<msg>"} with the given status
auto error(Status s, std::string_view msg) -> Response;

// Compare against a fixed token using constant-time equality. Use this
// instead of `tok == "secret"` in user code — `==` is a timing oracle.
auto bearer_static(std::string expected) -> Middleware;

// Bearer token guard — reads Authorization: Bearer <token>, calls verify(token).
auto bearer(std::function<bool(std::string_view)> verify) -> Middleware;

// Typed bearer guard — resolves the token to a principal T and stores it in context.
// Return std::nullopt from resolve() to reject with 401.
// Retrieve in the handler with web::api::principal<T>().
template<typename T>
inline auto bearer(std::function<std::optional<T>(std::string_view)> resolve) -> Middleware {
    return [r = std::move(resolve)](const Request& req, const Next& next) -> Response {
        const std::string_view auth = req.headers.get_view("authorization");
        if (auth.size() <= 7 || !detail::ascii_iequals(auth.substr(0, 7), "bearer ")) {
            return api::error(status::unauthorized, "missing token");
        }
        if (auto result = r(auth.substr(7))) {
            Context::current().states[typeid(detail::PrincipalKey<T>)] = std::move(*result);
            return next();
        }
        return api::error(status::unauthorized, "invalid token");
    };
}

// Retrieve the principal stored by bearer<T>(). Call only from handlers
// protected by a bearer<T> guard — throws std::bad_any_cast otherwise.
template<typename T>
inline auto principal() -> const T& {
    return std::any_cast<const T&>(Context::current().states.at(typeid(detail::PrincipalKey<T>)));
}
} // namespace web::api
