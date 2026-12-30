#include <revet/web.hpp>
#include <revet/background.hpp>
#include <revet/c_api.hpp>
#include <revet/crypto.hpp>
#include <revet/css_utils.hpp>
#include <revet/detail/reactor.hpp>
#include <revet/detail/stderr.hpp>
#include <revet/detail/timing.hpp>
#include <revet/html.hpp>
#include <revet/json_write.hpp>
#include <revet/log.hpp>
#include <revet/thread_pool.hpp>
#include <revet/upload.hpp>
#include <revet/websocket.hpp>

#if defined(__ARM_NEON) || defined(__aarch64__)
#include <arm_neon.h>
#endif
#ifdef __ARM_FEATURE_CRC32
#include <arm_acle.h>
#endif

#include <algorithm>
#include <arpa/inet.h>
#include <array>
#include <atomic>
#include <bit>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <climits>
#include <cmath>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <expected>
#include <fcntl.h>
#include <format>
#include <fstream>
#include <memory>
#include <mutex>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <optional>
#include <poll.h>
#include <print>
#include <ranges>
#include <shared_mutex>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>
#include <utility>
#include <vector>

WorkerPool::WorkerPool(int n) {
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

WorkerPool::~WorkerPool() {
    shutdown();
}

void WorkerPool::submit(std::function<void()> f) {
    {
        const std::scoped_lock lock(mu_);
        queue_.push(std::move(f));
    }
    cv_.notify_one();
}

auto WorkerPool::size() const -> int {
    return static_cast<int>(workers_.size());
}

void WorkerPool::shutdown() noexcept {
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

void WorkerPool::run() {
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

namespace web::detail {

auto status_to_string(const Status& s) -> std::string {
    return s.to_string();
}

auto new_lease_owner() noexcept -> LeaseOwner {
    static std::atomic<LeaseOwner> counter{1};
    return counter.fetch_add(1, std::memory_order_relaxed);
}

// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
static thread_local LeaseOwner current_lease_owner = new_lease_owner();

[[gnu::noinline]] auto lease_owner() -> LeaseOwner {
    return current_lease_owner;
}

[[gnu::noinline]] auto exchange_lease_owner(LeaseOwner owner) -> LeaseOwner {
    return std::exchange(current_lease_owner, owner);
}

auto pool_mutex() -> std::mutex& {
    static std::mutex mu;
    return mu;
}

auto request_pool() -> std::unique_ptr<WorkerPool>& {
    static std::unique_ptr<WorkerPool> p;
    return p;
}

auto io_pool() -> std::unique_ptr<WorkerPool>& {
    static std::unique_ptr<WorkerPool> p;
    return p;
}

void io_submit(std::function<void()> f) {
    {
        const std::scoped_lock lock(pool_mutex());
        if (WorkerPool* p = io_pool().get(); p != nullptr) {
            p->submit(std::move(f));
            return;
        }
    }
    f();
}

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
    std::uint64_t h0 = 0x9E3779B97F4A7C15ULL ^ static_cast<std::uint64_t>(n);
    std::uint64_t h1 = 0xBF58476D1CE4E5B9ULL;
    std::uint64_t h2 = 0x94D049BB133111EBULL;
    std::uint64_t h3 = 0xFF51AFD7ED558CCDULL;
    while (n >= 32) {
        std::uint64_t w0 = 0;
        std::uint64_t w1 = 0;
        std::uint64_t w2 = 0;
        std::uint64_t w3 = 0;
        std::memcpy(&w0, p, 8);
        std::memcpy(&w1, p + 8, 8);
        std::memcpy(&w2, p + 16, 8);
        std::memcpy(&w3, p + 24, 8);
        h0 = (h0 ^ w0) * 0xBF58476D1CE4E5B9ULL;
        h1 = (h1 ^ w1) * 0x94D049BB133111EBULL;
        h2 = (h2 ^ w2) * 0xFF51AFD7ED558CCDULL;
        h3 = (h3 ^ w3) * 0xC4CEB9FE1A85EC53ULL;
        p += 32;
        n -= 32;
    }
    std::uint64_t h = (h0 ^ (h0 >> 33U)) ^ ((h1 ^ (h1 >> 31U)) * 0x9E3779B97F4A7C15ULL) ^
                      ((h2 ^ (h2 >> 29U)) * 0xBF58476D1CE4E5B9ULL) ^ ((h3 ^ (h3 >> 27U)) * 0x94D049BB133111EBULL);
    while (n >= 8) {
        std::uint64_t w = 0;
        std::memcpy(&w, p, 8);
        h = (h ^ w) * 0xBF58476D1CE4E5B9ULL;
        h ^= h >> 31U;
        p += 8;
        n -= 8;
    }
    while (n > 0) {
        h = (h ^ *p++) * 0x94D049BB133111EBULL;
        --n;
    }
    h ^= h >> 33U;
    h *= 0xFF51AFD7ED558CCDULL;
    h ^= h >> 33U;
    return h;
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

// NOLINTBEGIN(cppcoreguidelines-pro-bounds-avoid-unchecked-container-access,cppcoreguidelines-pro-bounds-constant-array-index)
auto is_header_tchar(char c) noexcept -> bool {
    static constexpr std::array<std::uint8_t, 256> kTchar = [] constexpr -> std::array<std::uint8_t, 256> {
        std::array<std::uint8_t, 256> t{};
        for (unsigned u = '0'; u <= '9'; ++u) {
            t[u] = 1;
        }
        for (unsigned u = 'A'; u <= 'Z'; ++u) {
            t[u] = 1;
        }
        for (unsigned u = 'a'; u <= 'z'; ++u) {
            t[u] = 1;
        }
        for (const char ch : std::string_view("!#$%&'*+-.^_`|~")) {
            t[static_cast<unsigned char>(ch)] = 1;
        }
        return t;
    }();
    return kTchar[static_cast<unsigned char>(c)] != 0;
}
// NOLINTEND(cppcoreguidelines-pro-bounds-avoid-unchecked-container-access,cppcoreguidelines-pro-bounds-constant-array-index)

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

} // namespace web::detail

namespace web {

namespace config {
auto secure_cookies_flag() -> bool& {
    static bool flag = [] -> bool {
        const char* env = std::getenv("REVET_FORCE_SECURE_COOKIES");
        return env != nullptr && std::string_view(env) == "1";
    }();
    return flag;
}
} // namespace config

auto read_text(const std::filesystem::path& path) -> std::optional<std::string> {
    std::ifstream f(path, std::ios::binary);
    if (!f) {
        return std::nullopt;
    }
    return std::string(std::istreambuf_iterator<char>(f), {});
}

namespace detail {
auto parse_size(std::string_view text) -> std::optional<size_t> {
    text = detail::trim_sv(text);
    const size_t i = std::min(text.find_first_not_of("0123456789."), text.size());
    if (i == 0) {
        return std::nullopt;
    }
    const std::string_view num_sv = text.substr(0, i);
    double value = 0;
    const auto [ptr, ec] = std::from_chars(num_sv.data(), num_sv.data() + num_sv.size(), value);
    if (ec != std::errc{} || ptr != num_sv.data() + num_sv.size() || !std::isfinite(value)) {
        return std::nullopt;
    }
    std::string unit_raw;
    for (const char c : text.substr(i)) {
        if (c != ' ') {
            unit_raw.push_back(c);
        }
    }
    const std::string unit = detail::lower_ascii(unit_raw);
    double mult = 1;
    if (unit.empty() || unit == "b") {
        mult = 1;
    } else if (unit == "k" || unit == "kb" || unit == "kib") {
        mult = 1024.0;
    } else if (unit == "m" || unit == "mb" || unit == "mib") {
        mult = 1024.0 * 1024.0;
    } else if (unit == "g" || unit == "gb" || unit == "gib") {
        mult = 1024.0 * 1024.0 * 1024.0;
    } else {
        return std::nullopt;
    }
    const double bytes = value * mult;
    if (!(bytes >= 1) || bytes > 1e15) {
        return std::nullopt;
    }
    return static_cast<size_t>(bytes);
}

auto parse_binds(std::string_view text) -> std::vector<std::string> {
    return text | std::views::split(',') | std::views::filter([](auto part) -> bool { return !part.empty(); }) |
           std::views::transform([](auto part) -> std::string { return std::string(std::string_view(part)); }) |
           std::ranges::to<std::vector<std::string>>();
}
} // namespace detail

auto parse_arg(std::string_view flag, std::string_view value, long long lo, long long hi) -> long long {
    long long out = 0;
    const char* end = std::to_address(value.end());
    const auto [ptr, ec] = std::from_chars(std::to_address(value.begin()), end, out);
    if (ec != std::errc{} || ptr != end || out < lo || out > hi) {
        throw StartupError(std::format("{}: expected an integer in [{}, {}], got '{}'", flag, lo, hi, value), 2);
    }
    return out;
}

void init(int argc, char* const* argv) {
    auto& cfg = detail::server_config();
    constexpr long long k_max_threads = 4096;
    constexpr long long k_max_port = 65535;
    if (const char* binds = std::getenv("REVET_BIND")) {
        cfg.binds = detail::parse_binds(binds);
    }
    if (const char* dir = std::getenv("REVET_DATA_DIR"); dir != nullptr && *dir != '\0') {
        config::data_dir(dir);
    }
    if (const char* body = std::getenv("REVET_MAX_BODY")) {
        if (auto n = detail::parse_size(body)) {
            config::max_body_bytes(*n);
        }
    }
    const auto args = std::span(argv, static_cast<size_t>(argc)) | std::ranges::to<std::vector<std::string_view>>();
    for (size_t i = 1; i < args.size(); ++i) {
        const std::string_view arg = args.at(i);
        const bool has_value = i + 1 < args.size();
        if ((arg == "--port" || arg == "-p") && has_value) {
            cfg.port = static_cast<int>(parse_arg(arg, args.at(++i), 1, k_max_port));
        } else if (arg == "--bind" && has_value) {
            cfg.binds = detail::parse_binds(args.at(++i));
        } else if (arg == "--request-threads" && has_value) {
            cfg.request_threads = static_cast<int>(parse_arg(arg, args.at(++i), 0, k_max_threads));
        } else if (arg == "--io-threads" && has_value) {
            cfg.io_threads = static_cast<int>(parse_arg(arg, args.at(++i), 0, k_max_threads));
        } else if (arg == "--data-dir" && has_value) {
            config::data_dir(args.at(++i));
        } else if (arg == "--max-body" && has_value) {
            if (auto n = detail::parse_size(args.at(++i))) {
                config::max_body_bytes(*n);
            }
        }
    }
}

void Context::reset() {
    states.clear();
    files.clear();
    user.clear();
    html::detail::style_registry().clear();
    html::detail::ui_css_registry().clear();
    html::detail::ui_js_registry().clear();
}

namespace detail {

auto public_root() -> std::filesystem::path& {
    static std::filesystem::path root;
    return root;
}

auto mime_for(std::string_view path) -> std::string_view {
    const auto ext = std::filesystem::path(path).extension().string();
    if (ext == ".html") {
        return "text/html; charset=utf-8";
    }
    if (ext == ".css") {
        return "text/css; charset=utf-8";
    }
    if (ext == ".js" || ext == ".mjs") {
        return "application/javascript; charset=utf-8";
    }
    if (ext == ".json") {
        return "application/json; charset=utf-8";
    }
    if (ext == ".svg") {
        return "image/svg+xml";
    }
    if (ext == ".webp") {
        return "image/webp";
    }
    if (ext == ".avif") {
        return "image/avif";
    }
    if (ext == ".png") {
        return "image/png";
    }
    if (ext == ".jpg" || ext == ".jpeg") {
        return "image/jpeg";
    }
    if (ext == ".gif") {
        return "image/gif";
    }
    if (ext == ".ico") {
        return "image/x-icon";
    }
    if (ext == ".woff") {
        return "font/woff";
    }
    if (ext == ".woff2") {
        return "font/woff2";
    }
    if (ext == ".ttf") {
        return "font/ttf";
    }
    if (ext == ".otf") {
        return "font/otf";
    }
    if (ext == ".pdf") {
        return "application/pdf";
    }
    if (ext == ".xml") {
        return "application/xml; charset=utf-8";
    }
    if (ext == ".wasm") {
        return "application/wasm";
    }
    if (ext == ".txt") {
        return "text/plain; charset=utf-8";
    }
    return "application/octet-stream";
}

constexpr auto has_parent_part(std::string_view path) -> bool {
    return std::ranges::any_of(std::views::split(path, '/'),
                               [](const auto& part) -> bool { return std::string_view(part) == ".."; });
}
static_assert(has_parent_part("..") && has_parent_part("a/../b") && has_parent_part("a/.."));
static_assert(!has_parent_part("a/..b/c..") && !has_parent_part("...") && !has_parent_part(""));

auto canonical_root() -> const std::string& {
    struct Seen {
        std::string in;
        std::string canon;
    };
    thread_local Seen seen;
    static const std::string none;
    std::error_code ec;
    const auto& root = public_root();
    const std::filesystem::path cwd = root.empty() ? std::filesystem::current_path(ec) : std::filesystem::path{};
    if (ec) {
        return none;
    }
    const auto& in = root.empty() ? cwd : root;
    if (seen.canon.empty() || seen.in != in.native()) {
        const auto canon = std::filesystem::canonical(in, ec);
        if (ec) {
            return none;
        }
        seen.in = in.native();
        seen.canon = canon.string();
    }
    return seen.canon;
}

auto resolve_through_links(std::string_view path) -> std::filesystem::path {
    const std::string& base = canonical_root();
    if (base.empty()) {
        return {};
    }
    std::string joined;
    joined.reserve(base.size() + 1 + path.size());
    joined = base;
    if (!joined.ends_with('/')) {
        joined += '/';
    }
    const size_t prefix = joined.size();
    joined += path;
    std::array<char, PATH_MAX> resolved; // NOLINT(cppcoreguidelines-pro-type-member-init,hicpp-member-init)
    if (::realpath(joined.c_str(), resolved.data()) == nullptr) {
        return {};
    }
    const std::string_view target(resolved.data());
    if (target != base && !target.starts_with(std::string_view(joined).substr(0, prefix))) {
        return {};
    }
    return {target};
}

auto resolve_path(std::string_view path) -> std::filesystem::path {
    if (path.empty() || path.contains('\0') || path.starts_with('/') || has_parent_part(path)) {
        return {};
    }
    std::string full;
    if (!public_root().empty()) {
        const std::string& base = canonical_root();
        if (base.empty()) {
            return {};
        }
        full.reserve(base.size() + 1 + path.size());
        full = base;
        if (!full.ends_with('/')) {
            full += '/';
        }
    }
    const size_t prefix = full.size();
    for (const auto part_chars : std::views::split(path, '/')) {
        const std::string_view part(part_chars);
        if (part.empty() || part == ".") {
            continue;
        }
        if (full.size() > prefix) {
            full += '/';
        }
        full += part;
        struct stat st{};
        if (::lstat(full.c_str(), &st) != 0) {
            return {};
        }
        if (S_ISLNK(st.st_mode)) {
            return resolve_through_links(path);
        }
    }
    if (full.size() == prefix || path.ends_with('/') || path.ends_with("/.")) {
        return {};
    }
    return {std::move(full)};
}

auto FileCache::instance() -> FileCache& {
    static FileCache cache;
    return cache;
}

auto FileCache::find(const std::string& path, std::uintmax_t size, std::int64_t mtime_ticks)
    -> std::shared_ptr<const CachedFile> {
    const std::shared_lock lk(mu_);
    const auto it = files_.find(path);
    if (it == files_.end() || it->second.file->size != size || it->second.file->mtime_ticks != mtime_ticks) {
        return nullptr;
    }
    it->second.used.store(clock_.load(std::memory_order_relaxed), std::memory_order_relaxed);
    return it->second.file;
}

auto FileCache::store(const std::string& path, std::uintmax_t size, std::int64_t mtime_ticks, std::string& raw)
    -> std::shared_ptr<const CachedFile> {
    const std::size_t limit = config::file_cache_bytes();
    if (limit == 0 || raw.size() > limit) {
        return nullptr;
    }
    std::string gzipped;
    if (auto gz = gzip_compress(raw); gz && gz->size() < raw.size()) {
        gzipped = std::move(*gz);
    }
    const std::size_t cost = raw.size() + gzipped.size();
    if (cost > limit) {
        return nullptr;
    }
    auto file = std::make_shared<CachedFile>();
    file->size = size;
    file->mtime_ticks = mtime_ticks;
    file->raw = std::move(raw);
    file->gzipped = std::move(gzipped);
    const std::unique_lock lk(mu_);
    if (const auto it = files_.find(path); it != files_.end()) {
        bytes_ -= cost_of(*it->second.file);
        files_.erase(it);
    }
    if (bytes_ + cost > limit) {
        std::vector<std::pair<std::uint64_t, Map::iterator>> by_age;
        by_age.reserve(files_.size());
        for (auto it = files_.begin(); it != files_.end(); ++it) {
            by_age.emplace_back(it->second.used.load(std::memory_order_relaxed), it);
        }
        std::ranges::sort(by_age, {}, [](const auto& e) noexcept -> std::uint64_t { return e.first; });
        for (const auto& [used, it] : by_age) {
            if (bytes_ + cost <= limit) {
                break;
            }
            bytes_ -= cost_of(*it->second.file);
            files_.erase(it);
        }
    }
    bytes_ += cost;
    files_.try_emplace(path, file, clock_.fetch_add(2, std::memory_order_relaxed) + 1);
    return file;
}

void FileCache::clear() {
    const std::unique_lock lk(mu_);
    files_.clear();
    bytes_ = 0;
}

} // namespace detail

void PageCache::clear() {
    const std::unique_lock lk(mu_);
    entries_.clear();
    bytes_ = 0;
}

auto PageCache::bytes() const noexcept -> std::size_t {
    const std::shared_lock lk(mu_);
    return bytes_;
}

auto PageCache::entries() const noexcept -> std::size_t {
    const std::shared_lock lk(mu_);
    return entries_.size();
}

auto PageCache::compute_etag(std::string_view body) -> std::string {
    std::uint64_t h = 14695981039346656037ULL;
    for (const unsigned char c : body) {
        h ^= c;
        h *= 1099511628211ULL;
    }
    return std::format("W/\"{:x}-{:x}\"", body.size(), h);
}

auto PageCache::make_response(std::shared_ptr<const detail::CachedFile> file, std::string_view etag,
                              std::string_view content_type, std::string_view inm) -> Response {
    Response r;
    r.content_type = std::string(content_type);
    r.headers["ETag"] = std::string(etag);
    if (!inm.empty() && (inm == etag || inm == "*")) {
        r.status = status::not_modified;
        return r;
    }
    r.cached_file = std::move(file);
    return r;
}

auto PageCache::find(std::string_view key, std::uint64_t stamp) -> std::shared_ptr<const CachedPage> {
    if (max_bytes_ == 0) {
        return nullptr;
    }
    const std::shared_lock lk(mu_);
    const auto it = entries_.find(key);
    if (it == entries_.end() || it->second.page->stamp != stamp) {
        return nullptr;
    }
    it->second.used.store(clock_.load(std::memory_order_relaxed), std::memory_order_relaxed);
    return it->second.page;
}

auto PageCache::store(std::string_view key, std::uint64_t stamp, std::string& raw, const std::string& etag)
    -> std::shared_ptr<const detail::CachedFile> {
    if (max_bytes_ == 0 || raw.size() > max_bytes_) {
        return nullptr;
    }
    std::string gzipped;
    if (raw.size() >= detail::FileCache::k_min_file) {
        if (auto gz = detail::gzip_compress(raw); gz && gz->size() < raw.size()) {
            gzipped = std::move(*gz);
        }
    }
    const std::size_t cost = raw.size() + gzipped.size();
    if (cost > max_bytes_) {
        return nullptr;
    }
    auto file = std::make_shared<detail::CachedFile>();
    file->size = raw.size();
    file->raw = std::move(raw);
    file->gzipped = std::move(gzipped);
    auto page = std::make_shared<CachedPage>();
    page->stamp = stamp;
    page->etag = etag;
    page->file = file;

    const std::unique_lock lk(mu_);
    if (const auto it = entries_.find(key); it != entries_.end()) {
        bytes_ -= cost_of(*it->second.page);
        entries_.erase(it);
    }
    if (bytes_ + cost > max_bytes_) {
        std::vector<std::pair<std::uint64_t, Map::iterator>> by_age;
        by_age.reserve(entries_.size());
        for (auto it = entries_.begin(); it != entries_.end(); ++it) {
            by_age.emplace_back(it->second.used.load(std::memory_order_relaxed), it);
        }
        std::ranges::sort(by_age, {}, [](const auto& e) noexcept -> std::uint64_t { return e.first; });
        for (const auto& [used, it] : by_age) {
            if (bytes_ + cost <= max_bytes_) {
                break;
            }
            bytes_ -= cost_of(*it->second.page);
            entries_.erase(it);
        }
    }
    bytes_ += cost;
    entries_.try_emplace(std::string(key), std::move(page), clock_.fetch_add(2, std::memory_order_relaxed) + 1);
    return file;
}

namespace detail {

auto read_file(const std::filesystem::path& full_path, std::string_view content_type, std::string_view if_none_match)
    -> Response {
    std::error_code ec;
    if (full_path.empty()) {
        return {.body = "Not Found", .status = status::not_found};
    }
    const std::filesystem::directory_entry entry(full_path, ec);
    if (ec || !entry.is_regular_file(ec) || ec) {
        return {.body = "Not Found", .status = status::not_found};
    }
    const auto fsize = entry.file_size(ec);
    std::filesystem::file_time_type mtime{};
    if (!ec) {
        mtime = entry.last_write_time(ec);
    }
    std::string etag;
    if (!ec) {
        const auto ticks = mtime.time_since_epoch().count();
        etag = std::format("W/\"{}-{}\"", fsize, ticks);
        if (!if_none_match.empty() && (if_none_match == etag || if_none_match == "*")) {
            Response r;
            r.status = status::not_modified;
            r.content_type = std::string(content_type);
            r.headers["ETag"] = etag;
            r.headers["Cache-Control"] = "public, max-age=3600";
            return r;
        }
    }
    const bool cacheable = !ec && fsize >= FileCache::k_min_file && fsize <= FileCache::k_max_file &&
                           config::file_cache_bytes() != 0 && is_compressible_mime(content_type);
    const std::int64_t ticks = ec ? 0 : static_cast<std::int64_t>(mtime.time_since_epoch().count());
    std::shared_ptr<const CachedFile> cached =
        cacheable ? FileCache::instance().find(full_path.native(), fsize, ticks) : nullptr;
    std::string body;
    if (!cached) {
        std::ifstream f(full_path, std::ios::binary);
        if (!f) {
            return {.body = "Not Found", .status = status::not_found};
        }
        if (!ec && fsize > 0) {
            body.resize(static_cast<std::size_t>(fsize));
            f.read(body.data(), static_cast<std::streamsize>(fsize));
            body.resize(static_cast<std::size_t>(f.gcount()));
        } else {
            body.assign(std::istreambuf_iterator<char>(f), {});
        }
        if (cacheable && body.size() == fsize) {
            cached = FileCache::instance().store(full_path.native(), fsize, ticks, body);
            if (cached) {
                body.clear();
            }
        }
    }
    Response r{.body = std::move(body), .content_type = std::string(content_type)};
    r.cached_file = std::move(cached);
    if (!etag.empty()) {
        r.headers["ETag"] = std::move(etag);
    }
    r.headers["Cache-Control"] = "public, max-age=3600";
    return r;
}

auto is_compressible_mime(std::string_view ct) -> bool {
    return ct.starts_with("text/") || ct.starts_with("application/javascript") || ct.starts_with("application/json") ||
           ct.starts_with("image/svg+xml") || ct.starts_with("application/xml");
}

auto has_header_ci(const ParamMap& headers, std::string_view key) -> bool {
    const auto lower_eq = [](std::string_view a, std::string_view b) noexcept -> bool {
        if (a.size() != b.size()) {
            return false;
        }
        for (std::size_t i = 0; i < a.size(); ++i) {
            const auto xa = static_cast<unsigned char>(a[i]);
            const auto xb = static_cast<unsigned char>(b[i]);
            const auto la = (xa >= 'A' && xa <= 'Z') ? static_cast<unsigned char>(xa | 0x20U) : xa;
            const auto lb = (xb >= 'A' && xb <= 'Z') ? static_cast<unsigned char>(xb | 0x20U) : xb;
            if (la != lb) {
                return false;
            }
        }
        return true;
    };
    if (std::ranges::any_of(headers.data, [&](const auto& kv) -> bool { return lower_eq(kv.first, key); }) ||
        std::ranges::any_of(headers.views, [&](const auto& kv) -> bool { return lower_eq(kv.first, key); })) {
        return true;
    }
    for (std::size_t i = 0; i < headers.few_count; ++i) {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-constant-array-index)
        if (lower_eq(headers.few[i].first, key)) {
            return true;
        }
    }
    return false;
}

auto accepts_gzip(std::string_view ae) noexcept -> bool {
    const auto trim_ows = [](std::string_view sv) noexcept -> std::string_view {
        while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t')) {
            sv.remove_prefix(1);
        }
        while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t')) {
            sv.remove_suffix(1);
        }
        return sv;
    };
    const auto ieq = [](std::string_view a, std::string_view b) noexcept -> bool {
        if (a.size() != b.size()) {
            return false;
        }
        for (std::size_t i = 0; i < a.size(); ++i) {
            const auto xa = static_cast<unsigned char>(a[i]);
            const auto xb = static_cast<unsigned char>(b[i]);
            const auto la = (xa >= 'A' && xa <= 'Z') ? static_cast<unsigned char>(xa | 0x20U) : xa;
            const auto lb = (xb >= 'A' && xb <= 'Z') ? static_cast<unsigned char>(xb | 0x20U) : xb;
            if (la != lb) {
                return false;
            }
        }
        return true;
    };
    while (!ae.empty()) {
        const auto comma = ae.find(',');
        const std::string_view item = trim_ows(comma == std::string_view::npos ? ae : ae.substr(0, comma));
        ae = comma == std::string_view::npos ? std::string_view{} : ae.substr(comma + 1);
        const auto semi = item.find(';');
        const std::string_view coding = trim_ows(semi == std::string_view::npos ? item : item.substr(0, semi));
        if (!ieq(coding, "gzip")) {
            continue;
        }
        if (semi == std::string_view::npos) {
            return true;
        }
        std::string_view params = item.substr(semi + 1);
        bool q_zero = false;
        while (!params.empty()) {
            const auto next_semi = params.find(';');
            const std::string_view p = trim_ows(next_semi == std::string_view::npos ? params : params.substr(0, next_semi));
            params = next_semi == std::string_view::npos ? std::string_view{} : params.substr(next_semi + 1);
            const auto eq = p.find('=');
            if (eq != std::string_view::npos && ieq(trim_ows(p.substr(0, eq)), "q")) {
                const std::string_view qv = trim_ows(p.substr(eq + 1));
                if (!qv.empty() && qv.front() == '0') {
                    bool all_zero = true;
                    for (std::size_t i = 1; i < qv.size(); ++i) {
                        if (qv[i] != '.' && qv[i] != '0') {
                            all_zero = false;
                            break;
                        }
                    }
                    if (all_zero) {
                        q_zero = true;
                    }
                }
            }
        }
        if (!q_zero) {
            return true;
        }
    }
    return false;
}

void maybe_compress(const Request& req, Response& resp, bool is_head) {
    constexpr std::size_t kMinCompressBytes = 1024;
    if (is_head || resp.payload().size() < kMinCompressBytes || has_header_ci(resp.headers, "Content-Encoding") ||
        !is_compressible_mime(resp.content_type)) {
        return;
    }
    const std::string_view ae = req.headers.get_view("accept-encoding");
    if (!accepts_gzip(ae)) {
        return;
    }
    const auto mark_gzip = [&] -> void {
        resp.headers["Content-Encoding"] = "gzip";
        const auto ci_eq = [](std::string_view a, std::string_view b) noexcept -> bool {
            if (a.size() != b.size()) {
                return false;
            }
            for (std::size_t i = 0; i < a.size(); ++i) {
                const auto xa = static_cast<unsigned char>(a[i]);
                const auto xb = static_cast<unsigned char>(b[i]);
                if (((xa >= 'A' && xa <= 'Z') ? (xa | 0x20U) : xa) != ((xb >= 'A' && xb <= 'Z') ? (xb | 0x20U) : xb)) {
                    return false;
                }
            }
            return true;
        };
        const auto has_ae = [&](std::string_view val) -> bool {
            std::size_t pos = 0;
            while (pos < val.size()) {
                const std::size_t comma = val.find(',', pos);
                std::string_view tok = comma == std::string_view::npos ? val.substr(pos) : val.substr(pos, comma - pos);
                while (!tok.empty() && (tok.front() == ' ' || tok.front() == '\t')) {
                    tok.remove_prefix(1);
                }
                while (!tok.empty() && (tok.back() == ' ' || tok.back() == '\t')) {
                    tok.remove_suffix(1);
                }
                if (tok == "*" || ci_eq(tok, "accept-encoding")) {
                    return true;
                }
                if (comma == std::string_view::npos) {
                    break;
                }
                pos = comma + 1;
            }
            return false;
        };
        const auto merge_view_vary = [&](std::string_view existing) -> std::string {
            if (existing.empty()) {
                return "Accept-Encoding";
            }
            std::string merged;
            merged.reserve(existing.size() + 17);
            merged.append(existing);
            merged.append(", Accept-Encoding");
            return merged;
        };
        for (auto&& [k, v] : resp.headers.data) {
            if (ci_eq(k, "Vary")) {
                if (v.empty()) {
                    v = "Accept-Encoding";
                } else if (!has_ae(v)) {
                    v += ", Accept-Encoding";
                }
                return;
            }
        }
        for (std::size_t i = 0; i < resp.headers.few_count; ++i) {
            if (ci_eq(resp.headers.few[i].first, "Vary")) {
                const std::string_view existing = resp.headers.few[i].second;
                if (has_ae(existing)) {
                    return;
                }
                for (std::size_t j = i + 1; j < resp.headers.few_count; ++j) {
                    resp.headers.few[j - 1] = resp.headers.few[j];
                }
                --resp.headers.few_count;
                resp.headers.data["Vary"] = merge_view_vary(existing);
                return;
            }
        }
        for (auto it = resp.headers.views.begin(); it != resp.headers.views.end(); ++it) {
            if (ci_eq(it->first, "Vary")) {
                const std::string_view existing = it->second;
                if (has_ae(existing)) {
                    return;
                }
                resp.headers.views.erase(it);
                resp.headers.data["Vary"] = merge_view_vary(existing);
                return;
            }
        }
        resp.headers["Vary"] = "Accept-Encoding";
    };
    if (resp.cached_file && resp.body.empty()) {
        if (!resp.cached_file->gzipped.empty()) {
            resp.send_cached_gzip = true;
            mark_gzip();
        }
        return;
    }
    if (auto gz = gzip_compress(resp.body); gz && gz->size() < resp.body.size()) {
        resp.body = std::move(*gz);
        mark_gzip();
    }
}

auto get_cached_embedded_asset(std::string_view raw) -> const CachedEmbeddedAsset& {
    struct TlsSlot {
        const char* ptr = nullptr;
        std::size_t len = 0;
        const CachedEmbeddedAsset* asset = nullptr;
    };
    thread_local std::array<TlsSlot, 8> tls_cache{};
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
    const std::size_t slot_idx = (reinterpret_cast<std::uintptr_t>(raw.data()) >> 4U) & 7U;
    // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-constant-array-index)
    auto& tls = tls_cache[slot_idx];
    if (tls.ptr == raw.data() && tls.len == raw.size() && tls.asset != nullptr) {
        return *tls.asset;
    }

    struct AssetKey {
        const char* ptr = nullptr;
        std::size_t len = 0;
        auto operator==(const AssetKey&) const noexcept -> bool = default;
    };
    struct AssetKeyHash {
        auto operator()(const AssetKey& k) const noexcept -> std::size_t {
            // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
            return std::hash<std::uintptr_t>{}(reinterpret_cast<std::uintptr_t>(k.ptr)) ^
                   (std::hash<std::size_t>{}(k.len) * 1099511628211ULL);
        }
    };
    const AssetKey key{.ptr = raw.data(), .len = raw.size()};

    static std::shared_mutex mu;
    static std::unordered_map<AssetKey, std::unique_ptr<CachedEmbeddedAsset>, AssetKeyHash> cache;
    {
        const std::shared_lock rlk(mu);
        if (const auto it = cache.find(key); it != cache.end()) {
            tls = {.ptr = raw.data(), .len = raw.size(), .asset = it->second.get()};
            return *it->second;
        }
    }
    auto entry = std::make_unique<CachedEmbeddedAsset>();
    entry->raw_size = raw.size();
    entry->etag = std::format("\"{:016x}\"", etag_hash(raw));
    if (raw.size() >= 256) {
        if (auto gz = gzip_compress(raw); gz && gz->size() < raw.size()) {
            entry->gzipped = std::move(*gz);
        }
    }
    const std::unique_lock wlk(mu);
    auto& slot = cache[key];
    if (!slot) {
        slot = std::move(entry);
    }
    tls = {.ptr = raw.data(), .len = raw.size(), .asset = slot.get()};
    return *slot;
}

auto read_magic(const std::filesystem::path& p) -> std::array<unsigned char, 12> {
    std::array<unsigned char, 12> buf{};
    if (std::ifstream f{p, std::ios::binary}; f) {
        f.read(c_api::chars(std::span<unsigned char>(buf)), static_cast<std::streamsize>(buf.size()));
    }
    return buf;
}

auto detect_type(const std::filesystem::path& p) -> FileType {
    const auto b = read_magic(p);
    if (b.at(0) == 0xFF && b.at(1) == 0xD8 && b.at(2) == 0xFF) {
        return FileType::jpeg;
    }
    if (b.at(0) == 0x89 && b.at(1) == 'P' && b.at(2) == 'N' && b.at(3) == 'G' && b.at(4) == 0x0D && b.at(5) == 0x0A &&
        b.at(6) == 0x1A && b.at(7) == 0x0A) {
        return FileType::png;
    }
    if (b.at(0) == 'G' && b.at(1) == 'I' && b.at(2) == 'F' && b.at(3) == '8') {
        return FileType::gif;
    }
    if (b.at(0) == 'R' && b.at(1) == 'I' && b.at(2) == 'F' && b.at(3) == 'F' && b.at(8) == 'W' && b.at(9) == 'E' &&
        b.at(10) == 'B' && b.at(11) == 'P') {
        return FileType::webp;
    }
    if (b.at(0) == '%' && b.at(1) == 'P' && b.at(2) == 'D' && b.at(3) == 'F') {
        return FileType::pdf;
    }
    if (b.at(0) == 'P' && b.at(1) == 'K' && b.at(2) == 0x03 && b.at(3) == 0x04) {
        return FileType::zip;
    }
    return FileType::unknown;
}

auto sanitize_filename(std::string_view name) -> std::string {
    if (const auto p = name.find_last_of("/\\"); p != std::string_view::npos) {
        name = name.substr(p + 1);
    }
    std::string out = name | std::views::filter([](char c) -> bool {
                          const auto u = static_cast<unsigned char>(c);
                          return u >= 0x20 && u != 0x7F;
                      }) |
                      std::ranges::to<std::string>();
    const auto start = out.find_first_not_of('.');
    if (start == std::string::npos) {
        return "upload";
    }
    out.erase(0, start);
    constexpr std::size_t k_max_name = 200;
    if (out.size() > k_max_name) {
        const auto dot = out.rfind('.');
        const std::string ext = dot != std::string::npos && out.size() - dot <= 20 ? out.substr(dot) : "";
        std::size_t keep = k_max_name - ext.size();
        while (keep > 1 && (static_cast<unsigned char>(out[keep]) & 0xC0U) == 0x80U) {
            --keep;
        }
        out = out.substr(0, keep) + ext;
    }
    return out.empty() ? "upload" : out;
}

auto make_upload_tmp() -> std::filesystem::path {
    auto tmpl = (std::filesystem::temp_directory_path() / "revet_XXXXXX").string();
    if (::mkdtemp(tmpl.data()) == nullptr) {
        throw std::runtime_error("failed to create upload tmp dir");
    }
    return {tmpl};
}

auto parse_multipart(std::string_view body, std::string_view boundary, const std::filesystem::path& incoming_dir,
                     ParamMap& form_out) -> std::vector<UploadedFile> {
    std::vector<UploadedFile> files;
    const std::string delim = "--" + std::string(boundary);
    const std::string part_sep = "\r\n" + delim;

    size_t pos = body.find(delim);
    if (pos == std::string_view::npos) {
        return files;
    }
    pos += delim.size();

    std::size_t fields = 0;
    while (true) {
        if (pos + 2 > body.size()) {
            break;
        }
        if (body.substr(pos, 2) == "--") {
            break;
        }
        if (body.substr(pos, 2) != "\r\n") {
            break;
        }
        pos += 2;

        std::string field_name;
        std::string filename;
        std::string content_type;

        while (true) {
            const size_t eol = body.find("\r\n", pos);
            if (eol == std::string_view::npos) {
                return files;
            }
            if (eol == pos) {
                pos += 2;
                break;
            }

            const std::string_view hdr = body.substr(pos, eol - pos);
            pos = eol + 2;

            const auto colon = hdr.find(':');
            if (colon == std::string_view::npos) {
                continue;
            }

            const auto iequals_lower = [](std::string_view raw, std::string_view lower) noexcept -> bool {
                if (raw.size() != lower.size()) {
                    return false;
                }
                for (std::size_t i = 0; i < raw.size(); ++i) {
                    const unsigned char c = static_cast<unsigned char>(raw[i]);
                    const char lc = (c >= 'A' && c <= 'Z') ? static_cast<char>(c | 0x20U) : static_cast<char>(c);
                    if (lc != lower[i]) {
                        return false;
                    }
                }
                return true;
            };
            const std::string_view hname = hdr.substr(0, colon);
            std::string_view hval = hdr.substr(colon + 1);
            while (!hval.empty() && (hval.front() == ' ' || hval.front() == '\t')) {
                hval.remove_prefix(1);
            }

            if (iequals_lower(hname, "content-disposition")) {
                const auto extract_cd_param = [](std::string_view header,
                                                 std::string_view key) noexcept -> std::optional<std::string_view> {
                    size_t p = 0;
                    while (p < header.size()) {
                        size_t semi = p;
                        bool in_quotes = false;
                        while (semi < header.size()) {
                            const char c = header[semi];
                            if (c == '"' && (semi == p || header[semi - 1] != '\\')) {
                                in_quotes = !in_quotes;
                            } else if (c == ';' && !in_quotes) {
                                break;
                            }
                            ++semi;
                        }
                        std::string_view part = header.substr(p, semi - p);
                        p = semi < header.size() ? semi + 1 : header.size();
                        while (!part.empty() && (part.front() == ' ' || part.front() == '\t')) {
                            part.remove_prefix(1);
                        }
                        const size_t eq = part.find('=');
                        if (eq == std::string_view::npos) {
                            continue;
                        }
                        std::string_view pname = part.substr(0, eq);
                        while (!pname.empty() && (pname.back() == ' ' || pname.back() == '\t')) {
                            pname.remove_suffix(1);
                        }
                        if (pname.size() != key.size()) {
                            continue;
                        }
                        bool match = true;
                        for (size_t i = 0; i < key.size(); ++i) {
                            const auto a = static_cast<unsigned char>(pname[i]);
                            const auto b = static_cast<unsigned char>(key[i]);
                            if (((a >= 'A' && a <= 'Z') ? (a | 0x20U) : a) != b) {
                                match = false;
                                break;
                            }
                        }
                        if (!match) {
                            continue;
                        }
                        std::string_view val = part.substr(eq + 1);
                        while (!val.empty() && (val.front() == ' ' || val.front() == '\t')) {
                            val.remove_prefix(1);
                        }
                        while (!val.empty() && (val.back() == ' ' || val.back() == '\t')) {
                            val.remove_suffix(1);
                        }
                        if (val.size() >= 2 && val.front() == '"' && val.back() == '"') {
                            return val.substr(1, val.size() - 2);
                        }
                        if (!val.empty() && val.front() != '"') {
                            return val;
                        }
                        return std::nullopt;
                    }
                    return std::nullopt;
                };
                if (const auto n = extract_cd_param(hval, "name")) {
                    field_name.assign(n->data(), n->size());
                }
                if (const auto f = extract_cd_param(hval, "filename")) {
                    filename = sanitize_filename(*f);
                }
            } else if (iequals_lower(hname, "content-type")) {
                content_type.assign(hval.data(), hval.size());
            }
        }

        const size_t data_end = body.find(part_sep, pos);
        if (data_end == std::string_view::npos) {
            break;
        }

        const std::string_view data = body.substr(pos, data_end - pos);
        pos = data_end + part_sep.size();
        if (++fields > config::k_max_form_fields || files.size() >= config::k_max_form_files) {
            throw TooManyFields{};
        }

        if (!filename.empty()) {
            auto dest = incoming_dir / filename;
            if (std::filesystem::exists(dest)) {
                auto stem = dest.stem().string();
                auto ext = dest.extension().string();
                auto candidates = std::views::iota(1) | std::views::transform([&](int i) -> std::filesystem::path {
                                      return incoming_dir / std::format("{}_{}{}", stem, i, ext);
                                  });
                dest = *std::ranges::find_if(
                    candidates, [](const std::filesystem::path& p) -> bool { return !std::filesystem::exists(p); });
            }

            {
                std::ofstream out(dest, std::ios::binary);
                if (!out) {
                    break;
                }
                out.write(data.data(), static_cast<std::streamsize>(data.size()));
                out.flush();
                if (!out) {
                    out.close();
                    std::error_code ec;
                    std::filesystem::remove(dest, ec);
                    break;
                }
            }

            UploadedFile f;
            f.field_name = field_name;
            f.filename = dest.filename().string();
            f.content_type = content_type;
            f.detected_type = detect_type(dest);
            f.path = dest;
            files.push_back(std::move(f));
        } else if (!field_name.empty()) {
            form_out.data[field_name] = std::string(data);
        }
    }

    return files;
}

} // namespace detail

void set_public_root(std::filesystem::path root) {
    detail::public_root() = std::move(root);
}

auto serve_file(std::string_view path) -> Response {
    return detail::read_file(detail::resolve_path(path), detail::mime_for(path));
}

auto serve_file(std::string_view path, std::string_view content_type) -> Response {
    return detail::read_file(detail::resolve_path(path), content_type);
}

auto serve_file(const Request& req, std::string_view path) -> Response {
    return detail::read_file(detail::resolve_path(path), detail::mime_for(path), req.headers.get_view("if-none-match"));
}

auto serve_file(const Request& req, std::string_view path, std::string_view content_type) -> Response {
    return detail::read_file(detail::resolve_path(path), content_type, req.headers.get_view("if-none-match"));
}

auto serve_static_asset(const Request& req, std::string_view raw_body, std::string_view content_type,
                        std::string_view cache_control) -> Response {
    const auto& cached = detail::get_cached_embedded_asset(raw_body);
    const std::string_view inm = req.headers.get_view("if-none-match");
    Response resp;
    resp.content_type = std::string(content_type);
    if (!inm.empty() && (inm == cached.etag || inm == "*")) {
        resp.status = status::not_modified;
        resp.headers.data.replace(std::vector<std::string>{"Cache-Control", "ETag", "Vary"},
                                  std::vector<std::string>{std::string(cache_control), cached.etag, "Accept-Encoding"});
        return resp;
    }
    if (!cached.gzipped.empty() && detail::accepts_gzip(req.headers.get_view("accept-encoding"))) {
        resp.body = cached.gzipped;
        resp.headers.data.replace(
            std::vector<std::string>{"Cache-Control", "Content-Encoding", "ETag", "Vary"},
            std::vector<std::string>{std::string(cache_control), "gzip", cached.etag, "Accept-Encoding"});
    } else {
        resp.body.assign(raw_body.data(), raw_body.size());
        resp.headers.data.replace(std::vector<std::string>{"Cache-Control", "ETag", "Vary"},
                                  std::vector<std::string>{std::string(cache_control), cached.etag, "Accept-Encoding"});
    }
    return resp;
}

auto redirect_safe(std::string_view loc) -> Response {
    if (loc.empty() || loc.at(0) != '/') {
        return redirect("/");
    }
    if (loc.size() >= 2 && (loc.at(1) == '/' || loc.at(1) == '\\')) {
        return redirect("/");
    }
    for (const char c : loc) {
        const auto u = static_cast<unsigned char>(c);
        if (c == '\\' || u < 0x20 || u == 0x7F) {
            return redirect("/");
        }
    }
    return redirect(loc);
}

auto back(const Request& req) -> Response {
    const std::string referer = req.headers.get("referer");
    if (referer.empty()) {
        return redirect("/");
    }
    std::string_view ref = referer;
    if (ref.starts_with("http://") || ref.starts_with("https://")) {
        const size_t scheme_end = ref.find("://");
        const std::string_view after_scheme = ref.substr(scheme_end + 3);
        const size_t path_start = after_scheme.find('/');
        const std::string_view ref_host =
            path_start == std::string_view::npos ? after_scheme : after_scheme.substr(0, path_start);
        const std::string req_host = req.headers.get("host");
        if (req_host.empty() || detail::lower_ascii(ref_host) != detail::lower_ascii(req_host)) {
            return redirect("/");
        }
        ref = path_start == std::string_view::npos ? std::string_view("/") : after_scheme.substr(path_start);
    }
    return redirect_safe(ref);
}

auto to_response(html::Node n) -> Response {
    return to_response(std::string(std::move(n)));
}

auto match_route(std::string_view pattern, std::string_view path, ParamMap& out) -> bool {
    std::size_t first_colon = pattern.find(':');
    while (first_colon != std::string_view::npos && first_colon > 0 && pattern[first_colon - 1] != '/') {
        first_colon = pattern.find(':', first_colon + 1);
    }
    if (first_colon == std::string_view::npos) {
        if (pattern != path) {
            return false;
        }
        out.data.clear();
        out.few_count = 0;
        out.views.clear();
        return true;
    }
    if (first_colon > 0 && (path.size() < first_colon || path.compare(0, first_colon, pattern, 0, first_colon) != 0)) {
        return false;
    }

    auto next_seg = [](std::string_view s, std::size_t& pos, bool& done) noexcept -> std::string_view {
        const std::size_t slash = s.find('/', pos);
        if (slash == std::string_view::npos) {
            const auto seg = s.substr(pos);
            done = true;
            return seg;
        }
        const auto seg = s.substr(pos, slash - pos);
        pos = slash + 1;
        return seg;
    };

    std::array<std::pair<std::string_view, std::string_view>, 16> captured{};
    std::size_t p_pos = first_colon;
    std::size_t s_pos = first_colon;
    bool p_done = false;
    bool s_done = false;
    std::size_t param_count = 0;
    while (!p_done && !s_done) {
        const auto p_seg = next_seg(pattern, p_pos, p_done);
        const auto s_seg = next_seg(path, s_pos, s_done);
        if (p_seg.starts_with(':')) {
            if (param_count < captured.size()) {
                captured[param_count] = {p_seg.substr(1), s_seg};
            }
            ++param_count;
        } else if (p_seg != s_seg) {
            return false;
        }
    }
    if (p_done != s_done) {
        return false;
    }

    out.data.clear();
    out.few_count = 0;
    out.views.clear();
    if (param_count == 0) {
        return true;
    }
    if (param_count <= captured.size()) {
        std::vector<std::string> keys;
        std::vector<std::string> vals;
        keys.reserve(param_count);
        vals.reserve(param_count);
        if (param_count == 1) {
            const auto [k, v] = captured[0];
            keys.emplace_back(k);
            vals.push_back(v.contains('%') ? sanitize::url_decode_path(v) : std::string(v));
            out.data.replace(std::move(keys), std::move(vals));
            return true;
        }
        auto span = std::span(captured.data(), param_count);
        std::stable_sort(span.begin(), span.end(),
                         [](const auto& a, const auto& b) noexcept -> bool { return a.first < b.first; });
        for (std::size_t i = 0; i < param_count; ++i) {
            if (i + 1 < param_count && span[i].first == span[i + 1].first) {
                continue;
            }
            const auto [k, v] = span[i];
            keys.emplace_back(k);
            vals.push_back(v.contains('%') ? sanitize::url_decode_path(v) : std::string(v));
        }
        out.data.replace(std::move(keys), std::move(vals));
        return true;
    }
    p_pos = 0;
    s_pos = 0;
    p_done = false;
    s_done = false;
    while (!p_done && !s_done) {
        const auto p_seg = next_seg(pattern, p_pos, p_done);
        const auto s_seg = next_seg(path, s_pos, s_done);
        if (p_seg.starts_with(':')) {
            out.data[std::string(p_seg.substr(1))] = sanitize::url_decode_path(s_seg);
        }
    }
    return true;
}

void sort_dedup_views(std::vector<std::pair<std::string_view, std::string_view>>& v) {
    if (v.size() <= 1) {
        return;
    }
    if (v.size() <= 32) {
        // NOLINTBEGIN(cppcoreguidelines-pro-bounds-avoid-unchecked-container-access,cppcoreguidelines-pro-bounds-constant-array-index)
        const auto word = [](std::string_view s) noexcept -> std::uint64_t {
            std::uint64_t w = 0;
            if (s.size() >= sizeof(w)) {
                std::memcpy(&w, s.data(), sizeof(w));
                return std::endian::native == std::endian::little ? std::byteswap(w) : w;
            }
            for (std::size_t i = 0; i < s.size(); ++i) {
                w |= static_cast<std::uint64_t>(static_cast<unsigned char>(s[i])) << (56U - (i * 8U));
            }
            return w;
        };
        if (v.size() <= 24) {
            std::array<std::uint64_t, 24> words{};
            for (std::size_t i = 0; i < v.size(); ++i) {
                words[i] = word(v[i].first);
            }
            for (std::size_t i = 1; i < v.size(); ++i) {
                const auto cur = v[i];
                const std::uint64_t w = words[i];
                std::size_t j = i;
                while (j > 0 && (words[j - 1] > w || (words[j - 1] == w && cur.first < v[j - 1].first))) {
                    v[j] = v[j - 1];
                    words[j] = words[j - 1];
                    --j;
                }
                v[j] = cur;
                words[j] = w;
            }
        } else {
            struct Prefix {
                std::uint64_t hi = 0;
                std::uint64_t lo = 0;
                auto operator<=>(const Prefix&) const = default;
            };
            std::array<Prefix, 32> words{};
            for (std::size_t i = 0; i < v.size(); ++i) {
                const std::string_view key = v[i].first;
                words[i] = {.hi = word(key), .lo = key.size() > 8 ? word(key.substr(8)) : 0};
            }
            for (std::size_t i = 1; i < v.size(); ++i) {
                const auto cur = v[i];
                const Prefix w = words[i];
                std::size_t lo = 0;
                std::size_t hi = i;
                while (lo < hi) {
                    const std::size_t mid = lo + ((hi - lo) / 2);
                    if (w < words[mid] || (w == words[mid] && cur.first < v[mid].first)) {
                        hi = mid;
                    } else {
                        lo = mid + 1;
                    }
                }
                if (lo != i) {
                    const auto at = static_cast<std::ptrdiff_t>(lo);
                    const auto end = static_cast<std::ptrdiff_t>(i);
                    std::move_backward(v.begin() + at, v.begin() + end, v.begin() + end + 1);
                    std::move_backward(words.begin() + at, words.begin() + end, words.begin() + end + 1);
                    v[lo] = cur;
                    words[lo] = w;
                }
            }
        }
        // NOLINTEND(cppcoreguidelines-pro-bounds-avoid-unchecked-container-access,cppcoreguidelines-pro-bounds-constant-array-index)
    } else {
        std::stable_sort(v.begin(), v.end(),
                         [](const auto& a, const auto& b) noexcept -> bool { return a.first < b.first; });
    }
    std::size_t w = 0;
    for (std::size_t i = 0; i < v.size(); ++i) {
        if (i + 1 < v.size() && v[i].first == v[i + 1].first) {
            continue;
        }
        if (w != i) {
            v[w] = v[i];
        }
        ++w;
    }
    v.resize(w);
}

void parse_params_views_into(std::string_view s, ParamMap& out, char pair_sep, bool url_decode) {
    std::size_t pos = 0;
    while (pos <= s.size()) {
        const std::size_t amp = s.find(pair_sep, pos);
        const std::string_view pair = (amp == std::string_view::npos) ? s.substr(pos) : s.substr(pos, amp - pos);
        if (const std::size_t sep = pair.find('='); sep != std::string_view::npos) {
            const auto key = detail::trim_sv(pair.substr(0, sep), " \t\r\n");
            const auto val = detail::trim_sv(pair.substr(sep + 1), " \t\r\n");
            if (!key.empty()) {
                const bool k_enc = url_decode && key.find_first_of("%+") != std::string_view::npos;
                const bool v_enc = url_decode && val.find_first_of("%+") != std::string_view::npos;
                if (!k_enc && !v_enc) {
                    if (!out.data.empty()) {
                        if (const auto it = out.data.find(key); it != out.data.end()) {
                            out.data.erase(it);
                        }
                    }
                    out.views.emplace_back(key, val);
                } else {
                    out.data[k_enc ? sanitize::url_decode(key) : std::string(key)] =
                        v_enc ? sanitize::url_decode(val) : std::string(val);
                }
            }
        }
        if (amp == std::string_view::npos) {
            break;
        }
        pos = amp + 1;
    }
}

auto parse_params_into(std::string_view s, ParamMap& out, char pair_sep, bool url_decode) -> bool {
    const auto decode_maybe = [url_decode](std::string_view sv) -> std::string {
        if (url_decode && sv.find_first_of("%+") != std::string_view::npos) {
            return sanitize::url_decode(sv);
        }
        return std::string(sv);
    };
    const bool bulk = out.data.empty();
    bool complete = true;
    std::size_t taken = 0;
    std::vector<std::pair<std::string, std::string>> pairs;
    if (bulk) {
        pairs.reserve(8);
    }
    std::size_t pos = 0;
    while (pos <= s.size()) {
        const std::size_t amp = s.find(pair_sep, pos);
        const std::string_view pair = (amp == std::string_view::npos) ? s.substr(pos) : s.substr(pos, amp - pos);
        if (const std::size_t sep = pair.find('='); sep != std::string_view::npos) {
            const auto key = detail::trim_sv(pair.substr(0, sep), " \t\r\n");
            const auto val = detail::trim_sv(pair.substr(sep + 1), " \t\r\n");
            if (!key.empty()) {
                if (++taken > config::k_max_form_fields) {
                    complete = false;
                    break;
                }
                if (bulk) {
                    pairs.emplace_back(decode_maybe(key), decode_maybe(val));
                } else {
                    out.data[decode_maybe(key)] = decode_maybe(val);
                }
            }
        }
        if (amp == std::string_view::npos) {
            break;
        }
        pos = amp + 1;
    }
    if (bulk && !pairs.empty()) {
        std::stable_sort(pairs.begin(), pairs.end(),
                         [](const auto& a, const auto& b) noexcept -> bool { return a.first < b.first; });
        std::vector<std::string> keys;
        std::vector<std::string> vals;
        keys.reserve(pairs.size());
        vals.reserve(pairs.size());
        for (std::size_t i = 0; i < pairs.size(); ++i) {
            if (i + 1 < pairs.size() && pairs[i].first == pairs[i + 1].first) {
                continue;
            }
            keys.push_back(std::move(pairs[i].first));
            vals.push_back(std::move(pairs[i].second));
        }
        out.data.replace(std::move(keys), std::move(vals));
    }
    return complete;
}

auto parse_params(std::string_view s, char pair_sep, bool url_decode) -> ParamMap {
    ParamMap out;
    (void)parse_params_into(s, out, pair_sep, url_decode);
    return out;
}

namespace detail {
auto format_sockaddr(const sockaddr_storage& ss) -> std::string {
    std::array<char, INET6_ADDRSTRLEN> buf{};
    if (ss.ss_family == AF_INET) {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
        const auto* a = reinterpret_cast<const sockaddr_in*>(&ss);
        if (inet_ntop(AF_INET, &a->sin_addr, buf.data(), buf.size()) != nullptr) {
            return buf.data();
        }
    } else if (ss.ss_family == AF_INET6) {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
        const auto* a = reinterpret_cast<const sockaddr_in6*>(&ss);
        if (inet_ntop(AF_INET6, &a->sin6_addr, buf.data(), buf.size()) != nullptr) {
            return buf.data();
        }
    }
    return {};
}

auto peer_ip(int fd) -> std::string {
    sockaddr_storage ss{};
    socklen_t len = sizeof(ss);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
    if (getpeername(fd, reinterpret_cast<sockaddr*>(&ss), &len) != 0) {
        return {};
    }
    return format_sockaddr(ss);
}

void append_strip_crlf(std::string& out, std::string_view s) {
    if (!has_crlf_or_nul(s)) {
        out.append(s.data(), s.size());
        return;
    }
    for (const char c : s) {
        if (c != '\r' && c != '\n' && c != '\0') {
            out.push_back(c);
        }
    }
}

auto strip_crlf(std::string_view s) -> std::string {
    if (!has_crlf_or_nul(s)) {
        return std::string(s);
    }
    std::string out;
    out.reserve(s.size());
    for (const char c : s) {
        if (c != '\r' && c != '\n' && c != '\0') {
            out += c;
        }
    }
    return out;
}

class ReadDeadline {
public:
    explicit ReadDeadline(int fd) : fd_(fd) {}

    [[nodiscard]] auto passed(std::size_t received) -> bool {
        const auto now = std::chrono::steady_clock::now();
        if (!start_) {
            start_ = now;
            timeval tv{};
            socklen_t len = sizeof(tv);
            (void)::getsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, &tv, &len);
            limit_ = std::chrono::seconds(tv.tv_sec) + std::chrono::microseconds(tv.tv_usec);
        }
        constexpr std::size_t k_bytes_per_ms = 16;
        return limit_ > std::chrono::microseconds::zero() &&
               now - *start_ > limit_ + std::chrono::milliseconds(received / k_bytes_per_ms);
    }

private:
    int fd_;
    std::optional<std::chrono::steady_clock::time_point> start_;
    std::chrono::microseconds limit_{};
};
} // namespace detail

auto parse_request(int fd, std::string* leftover, std::string* prefetched) -> Request {
    std::string raw;
    if (prefetched != nullptr && !prefetched->empty()) {
        raw = std::move(*prefetched);
        prefetched->clear();
    } else {
        raw.reserve(4096);
    }

    const auto recv_onto = [fd](std::string& into, std::size_t room) -> ssize_t {
        const std::size_t had = into.size();
        ssize_t n = 0;
        into.resize_and_overwrite(had + room, [&](char* buf, std::size_t /*cap*/) noexcept -> std::size_t {
            // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
            n = recv(fd, buf + had, room, 0);
            return had + (n > 0 ? static_cast<std::size_t>(n) : 0);
        });
        return n;
    };

    constexpr std::size_t kMaxHeaderBytes = 64UL * 1024UL;
    std::size_t header_end = raw.find("\r\n\r\n");
    detail::ReadDeadline head_deadline(fd);
    while (header_end == std::string::npos) {
        if (raw.size() >= kMaxHeaderBytes) {
            break;
        }
        const std::size_t scan_from = raw.size() >= 3 ? raw.size() - 3 : 0;
        const std::size_t room = std::min<std::size_t>(4096, kMaxHeaderBytes - raw.size());
        const ssize_t n = recv_onto(raw, room);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            break;
        }
        header_end = raw.find("\r\n\r\n", scan_from);
        if (header_end == std::string::npos && head_deadline.passed(0)) {
            break;
        }
    }
    if (raw.empty() || header_end == std::string::npos) {
        return {};
    }

    Request req;
    req.raw_buf_ = std::make_shared<std::string>(std::move(raw));
    std::string& backing = *req.raw_buf_;
    const std::string_view req_str(backing);
    const size_t first_line_end = req_str.find("\r\n");
    if (first_line_end == std::string_view::npos || first_line_end > header_end) {
        return {};
    }
    const std::string_view first_line = req_str.substr(0, first_line_end);

    const size_t m_end = first_line.find(' ');
    if (m_end == std::string_view::npos) {
        return {};
    }
    const std::string_view m_str = first_line.substr(0, m_end);

    if (m_str == "GET") {
        req.method = Method::GET;
    } else if (m_str == "POST") {
        req.method = Method::POST;
    } else if (m_str == "PUT") {
        req.method = Method::PUT;
    } else if (m_str == "DELETE") {
        req.method = Method::DEL;
    } else if (m_str == "PATCH") {
        req.method = Method::PATCH;
    } else if (m_str == "HEAD") {
        req.method = Method::HEAD;
    } else if (m_str == "OPTIONS") {
        req.method = Method::OPTIONS;
    } else {
        req.method = Method::UNKNOWN;
    }

    const size_t p_end = first_line.find(' ', m_end + 1);
    if (p_end == std::string_view::npos) {
        return {};
    }
    const std::string_view full_path = first_line.substr(m_end + 1, p_end - (m_end + 1));
    std::string_view ver_sv = first_line.substr(p_end + 1);
    while (!ver_sv.empty() && (ver_sv.back() == ' ' || ver_sv.back() == '\t')) {
        ver_sv.remove_suffix(1);
    }
    req.http_version.assign(ver_sv.data(), ver_sv.size());

    if (const size_t q_idx = full_path.find('?'); q_idx != std::string_view::npos) {
        req.path = Url(std::string(full_path.substr(0, q_idx)));
        req.raw_path_ = full_path.substr(0, q_idx);
        req.query.views.reserve(8);
        parse_params_views_into(full_path.substr(q_idx + 1), req.query, '&', true);
        sort_dedup_views(req.query.views);
    } else {
        req.path = Url(std::string(full_path));
        req.raw_path_ = full_path;
    }

    size_t head_start = first_line_end + 2;
    size_t content_length = 0;
    int content_length_count = 0;
    bool content_length_bad = false;
    bool saw_transfer_encoding = false;
    bool duplicate_routing_header = false;
    std::uint8_t seen_routing = 0;
    const auto routing_bit = [](std::string_view key) noexcept -> std::uint8_t {
        if (key == "host") {
            return 1U << 0U;
        }
        if (key == "origin") {
            return 1U << 1U;
        }
        if (key == "upgrade") {
            return 1U << 2U;
        }
        if (key == "connection") {
            return 1U << 3U;
        }
        if (key == "sec-websocket-key") {
            return 1U << 4U;
        }
        if (key == "sec-websocket-version") {
            return 1U << 5U;
        }
        return 0;
    };
    req.headers.views.reserve(16);
    while (head_start < header_end) {
        const size_t line_end = req_str.find("\r\n", head_start);
        if (line_end == std::string_view::npos || line_end == head_start) {
            break;
        }

        const std::string_view line = req_str.substr(head_start, line_end - head_start);
        if (!line.empty() && (line.front() == ' ' || line.front() == '\t')) {
            return {};
        }
        const size_t sep = line.find(':');
        if (sep == std::string_view::npos || sep == 0) {
            return {};
        }
        const std::string_view raw_key = line.substr(0, sep);
        if (!detail::is_header_tchar_all(raw_key)) {
            return {};
        }
        const std::string_view raw_val = line.substr(sep + 1);
        if (detail::has_crlf_or_nul(raw_val)) {
            return {};
        }
        const std::string_view val_sv = detail::trim_sv(raw_val, " \t");

        // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
        char* const kptr = backing.data() + head_start;
        for (std::size_t ki = 0; ki < sep; ++ki) {
            // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
            const unsigned char ch = static_cast<unsigned char>(kptr[ki]);
            if (ch >= 'A' && ch <= 'Z') {
                // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
                kptr[ki] = static_cast<char>(ch | 0x20U);
            }
        }
        const std::string_view lkey(kptr, sep);

        if (const std::uint8_t bit = routing_bit(lkey); bit != 0) {
            if ((seen_routing & bit) != 0) {
                duplicate_routing_header = true;
            }
            seen_routing |= bit;
        }
        if (lkey == "cookie") {
            parse_params_views_into(val_sv, req.cookies, ';', false);
        } else if (lkey == "content-length") {
            ++content_length_count;
            unsigned long long n = 0;
            const char* const begin = val_sv.data();
            const char* const end = begin + val_sv.size();
            const auto [ptr, ec] = std::from_chars(begin, end, n);
            const bool too_big = ec == std::errc::result_out_of_range;
            if (ptr != end || (ec != std::errc{} && !too_big)) {
                content_length_bad = true;
            } else if (too_big || n > config::max_body_bytes()) {
                req.body_too_large = true;
                content_length = 0;
            } else {
                content_length = static_cast<size_t>(n);
            }
        } else if (lkey == "transfer-encoding") {
            saw_transfer_encoding = true;
        }
        req.headers.views.emplace_back(lkey, val_sv);
        head_start = line_end + 2;
    }
    sort_dedup_views(req.headers.views);
    sort_dedup_views(req.cookies.views);

    if (content_length_bad || content_length_count > 1 || saw_transfer_encoding || duplicate_routing_header) {
        return {};
    }
    if (req.body_too_large) {
        return req;
    }

    const std::size_t body_offset = header_end + 4;
    const bool expects_body = content_length_count > 0 && (req.method == Method::POST || req.method == Method::PUT ||
                                                           req.method == Method::PATCH || req.method == Method::DEL);

    if (!expects_body) {
        if (content_length == 0 && leftover != nullptr && backing.size() > body_offset) {
            leftover->assign(backing, body_offset);
        }
        return req;
    }

    {
        const std::string_view initial_body = req_str.substr(body_offset);
        if (initial_body.size() < content_length && req.http_version == "HTTP/1.1" &&
            detail::ascii_iequals(req.headers.get_view("expect"), "100-continue")) {
            send_all(fd, "HTTP/1.1 100 Continue\r\n\r\n");
        }
        std::string body;
        constexpr std::size_t kRecvChunk = 65536;
        body.reserve(std::min<std::size_t>(std::max(content_length, initial_body.size()), kRecvChunk));
        body.append(initial_body);
        detail::ReadDeadline body_deadline(fd);
        while (body.size() < content_length) {
            const std::size_t rem = content_length - body.size();
            const std::size_t want = rem >= kRecvChunk ? kRecvChunk : std::min<std::size_t>(rem + 4096, kRecvChunk);
            const ssize_t n = recv_onto(body, want);
            if (n < 0 && errno == EINTR) {
                continue;
            }
            if (n <= 0 || (body.size() < content_length && body_deadline.passed(body.size()))) {
                break;
            }
        }
        if (body.size() < content_length) {
            return {};
        }
        if (body.size() > content_length) {
            if (leftover != nullptr) {
                leftover->assign(body, content_length);
            }
            body.resize(content_length);
        } else if (leftover != nullptr) {
            leftover->clear();
        }

        const std::string_view ctv = req.headers.get_view("content-type");
        const std::string_view mp_prefix = "multipart/form-data";
        if (ctv.starts_with(mp_prefix)) {
            const auto bp = ctv.find("boundary=");
            if (bp != std::string_view::npos) {
                std::string_view boundary = ctv.substr(bp + 9);
                if (const auto semi = boundary.find(';'); semi != std::string_view::npos) {
                    boundary = boundary.substr(0, semi);
                }
                boundary = detail::trim_sv(boundary, " \t");
                if (boundary.size() >= 2 && boundary.front() == '"' && boundary.back() == '"') {
                    boundary = boundary.substr(1, boundary.size() - 2);
                }
                if (!boundary.empty()) {
                    auto guard = std::make_shared<detail::TempDirGuard>(detail::make_upload_tmp());
                    auto& ctx = Context::current();
                    try {
                        ctx.files = detail::parse_multipart(body, boundary, guard->path, req.form);
                    } catch (const detail::TooManyFields&) {
                        req.body_too_large = true;
                        return req;
                    }
                    req.files = ctx.files;
                    req.upload_tmp_guard = std::move(guard);
                }
            }
        } else if (ctv.starts_with("application/json")) {
            req.raw_body = std::move(body);
        } else {
            req.body_too_large = !parse_params_into(body, req.form);
        }
    }

    return req;
}

auto send_all(int fd, std::string_view data) -> bool {
    while (!data.empty()) {
        const ssize_t sent = ::send(fd, data.data(), data.size(), 0);
        if (sent < 0 && errno == EINTR) {
            continue;
        }
        if (sent <= 0) {
            return false;
        }
        data.remove_prefix(static_cast<size_t>(sent));
    }
    return true;
}

auto send_response(int fd, const Response& resp, bool head_only, bool keep_alive) -> bool {
    std::string head;
    head.reserve(240 + (resp.headers.data.size() * 64) + (resp.cookies.data.size() * 100));
    head.append("HTTP/1.1 ");
    {
        std::array<char, 16> num_buf{};
        const auto [p, ec] = std::to_chars(num_buf.data(), num_buf.data() + num_buf.size(), resp.status.code);
        if (ec == std::errc{}) {
            head.append(num_buf.data(), static_cast<std::size_t>(p - num_buf.data()));
        }
    }
    head.push_back(' ');
    detail::append_strip_crlf(head, resp.status.text);
    head.append("\r\nContent-Type: ");
    detail::append_strip_crlf(head, resp.content_type);
    const bool has_body_length = !(resp.status.code >= 100 && resp.status.code < 200) && resp.status.code != 204;
    if (has_body_length) {
        head.append("\r\nContent-Length: ");
        std::array<char, 24> len_buf{};
        const auto [p, ec] = std::to_chars(len_buf.data(), len_buf.data() + len_buf.size(), resp.payload().size());
        if (ec == std::errc{}) {
            head.append(len_buf.data(), static_cast<std::size_t>(p - len_buf.data()));
        }
    }
    if (keep_alive) {
        head.append(kKeepAliveHeaders);
    } else {
        head.append("\r\nConnection: close\r\n");
    }

    if (!resp.location.empty()) {
        head.append("Location: ");
        detail::append_strip_crlf(head, resp.location);
        head.append("\r\n");
    }
    const auto emit_header = [&](std::string_view k, std::string_view v) -> void {
        if (!detail::has_crlf_or_nul(k) && !k.contains(':')) {
            if (k.empty()) {
                return;
            }
            head.append(k);
        } else {
            std::string clean_k = detail::strip_crlf(k);
            std::erase(clean_k, ':');
            if (clean_k.empty()) {
                return;
            }
            head.append(clean_k);
        }
        head.append(": ");
        detail::append_strip_crlf(head, v);
        head.append("\r\n");
    };
    for (const auto& [k, v] : resp.headers.data) {
        emit_header(k, v);
    }
    for (std::size_t i = 0; i < resp.headers.few_count; ++i) {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-constant-array-index)
        emit_header(resp.headers.few[i].first, resp.headers.few[i].second);
    }
    for (const auto& [k, v] : resp.headers.views) {
        emit_header(k, v);
    }
    {
        const bool secure = web::config::secure_cookies();
        const std::string_view suffix = secure ? "; Secure" : "";
        for (const auto& [k, v] : resp.cookies.data) {
            std::string clean_k = detail::strip_crlf(k);
            std::erase_if(clean_k, [](char c) -> bool { return c == ';' || c == '='; });
            if (clean_k.empty()) {
                continue;
            }
            std::string clean_v = detail::strip_crlf(v);
            std::erase(clean_v, ';');
            head.append("Set-Cookie: ");
            head.append(clean_k);
            head.push_back('=');
            if (clean_v.empty()) {
                head.append("; Path=/; HttpOnly; SameSite=Lax; Max-Age=0");
                head.append(suffix);
                head.append("\r\n");
            } else {
                head.append(clean_v);
                head.append("; Path=/; HttpOnly; SameSite=Lax");
                if (resp.cookie_max_age) {
                    head.append("; Max-Age=");
                    std::array<char, 24> age_buf{};
                    const auto [p, ec] =
                        std::to_chars(age_buf.data(), age_buf.data() + age_buf.size(), *resp.cookie_max_age);
                    if (ec == std::errc{}) {
                        head.append(age_buf.data(), static_cast<std::size_t>(p - age_buf.data()));
                    }
                }
                head.append(suffix);
                head.append("\r\n");
            }
        }
    }
    head.append("\r\n");
    const bool no_wire_body = head_only || !has_body_length || resp.status.code == 304 || resp.payload().empty();
    if (no_wire_body) {
        return send_all(fd, head);
    }
    std::string_view h(head);
    std::string_view b = resp.payload();
    while (!h.empty() || !b.empty()) {
        std::array<iovec, 2> iov{};
        int iovcnt = 0;
        if (!h.empty()) {
            iov.at(static_cast<size_t>(iovcnt++)) = c_api::iov_of(h);
        }
        if (!b.empty()) {
            iov.at(static_cast<size_t>(iovcnt++)) = c_api::iov_of(b);
        }
        const ssize_t sent = ::writev(fd, iov.data(), iovcnt);
        if (sent < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        if (sent == 0) {
            return false;
        }
        auto n = static_cast<size_t>(sent);
        if (!h.empty()) {
            const size_t take = std::min(n, h.size());
            h.remove_prefix(take);
            n -= take;
        }
        if (n > 0 && !b.empty()) {
            b.remove_prefix(std::min(n, b.size()));
        }
    }
    return true;
}

void SSEWriter::send(std::string_view data, std::string_view event, std::string_view id) const {
    std::string msg;
    if (!id.empty()) {
        msg += std::format("id: {}\n", detail::strip_crlf(id));
    }
    if (!event.empty()) {
        msg += std::format("event: {}\n", detail::strip_crlf(event));
    }
    while (!data.empty()) {
        const std::size_t end = std::min(data.find_first_of("\r\n"), data.size());
        msg += "data: ";
        msg += data.substr(0, end);
        msg += '\n';
        data.remove_prefix(end);
        data.remove_prefix(data.starts_with("\r\n") ? 2 : std::min<std::size_t>(1, data.size()));
    }
    msg += '\n';
    send_all(fd, msg);
}

void SSEWriter::comment(std::string_view text) const {
    std::string msg = ": ";
    msg += detail::strip_crlf(text);
    msg += "\n\n";
    send_all(fd, msg);
}

auto SSEWriter::alive() const -> bool {
    std::array<char, 256> buf{};
    for (int i = 0; i < 16; ++i) {
        const ssize_t r = ::recv(fd, buf.data(), buf.size(), MSG_DONTWAIT);
        if (r > 0) {
            continue;
        }
        if (r == 0) {
            return false;
        }
        if (errno == EINTR) {
            continue;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            return true;
        }
        return false;
    }
    return true;
}

auto server_timing_middleware() -> Middleware {
    return [](const Request& /*req*/, const Next& next) -> Response {
        detail::TimingContext ctx;
        detail::TimingContext* const prev = detail::active_timing_ctx();
        detail::active_timing_ctx() = &ctx;
        const auto t0 = std::chrono::steady_clock::now();
        struct Restore {
            detail::TimingContext* prev;
            explicit Restore(detail::TimingContext* p) noexcept : prev(p) {}
            ~Restore() {
                detail::active_timing_ctx() = prev;
            }
            Restore(const Restore&) = delete;
            auto operator=(const Restore&) -> Restore& = delete;
            Restore(Restore&&) = delete;
            auto operator=(Restore&&) -> Restore& = delete;
        };
        const Restore restore(prev);

        Response resp = next();
        const double total_ms =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        std::string hdr;
        hdr.reserve((ctx.count * 24) + 24);
        for (std::size_t i = 0; i < ctx.count; ++i) {
            if (!hdr.empty()) {
                hdr += ", ";
            }
            const auto& e = ctx.entries.at(i);
            hdr += std::format("{};dur={:.2f}", e.name(), e.dur_ms);
        }
        if (!hdr.empty()) {
            hdr += ", ";
        }
        hdr += std::format("total;dur={:.2f}", total_ms);
        resp.headers["Server-Timing"] = std::move(hdr);
        return resp;
    };
}

auto page_etag_middleware() -> Middleware {
    return [](const Request& req, const Next& next) -> Response {
        Response resp = next();
        if (req.method != Method::GET || resp.status.code != 200 || resp.body.empty() || resp.cached_file ||
            !resp.content_type.starts_with("text/html") || detail::has_header_ci(resp.headers, "ETag") ||
            detail::has_header_ci(resp.headers, "Cache-Control")) {
            return resp;
        }
        const auto is_hx = [](const auto& kv) -> bool {
            const std::string_view k = kv.first;
            return k.size() > 3 &&
                   (k.starts_with("hx-") || k.starts_with("HX-") || k.starts_with("Hx-") || k.starts_with("hX-"));
        };
        if (std::ranges::any_of(resp.headers.data, is_hx)) {
            return resp;
        }
        const std::string etag = std::format("W/\"{:016x}\"", detail::etag_hash(resp.body));
        resp.headers["Cache-Control"] = "private, no-cache";
        if (const std::string_view inm = req.headers.get_view("if-none-match"); !inm.empty() && inm.contains(etag)) {
            resp.status = status::not_modified;
            resp.body.clear();
        }
        resp.headers["ETag"] = etag;
        return resp;
    };
}

auto error_handlers() -> std::flat_map<int, Handler>& {
    static std::flat_map<int, Handler> handlers;
    return handlers;
}

void on_error(Status status, Handler h) {
    error_handlers()[status.code] = std::move(h);
}

auto error_page_renderer() -> ErrorPage& {
    static ErrorPage renderer;
    return renderer;
}

void on_error_page(ErrorPage f) {
    error_page_renderer() = std::move(f);
}

auto error_page(const Request& req, Status s, std::string_view message) -> Response {
    Response resp;
    if (const auto& render = error_page_renderer()) {
        resp = render(req, s, message);
    } else {
        resp.body = message.empty() ? std::format("{} {}", s.code, s.text) : std::string(message);
        resp.content_type = "text/plain; charset=utf-8";
    }
    resp.status = s;
    return resp;
}

auto bad_request(const Request& req, std::string_view message) -> Response {
    return error_page(req, status::bad_request, message);
}

auto not_found(const Request& req, std::string_view message) -> Response {
    return error_page(req, status::not_found, message);
}

auto forbidden(const Request& req, std::string_view message) -> Response {
    return error_page(req, status::forbidden, message);
}

namespace detail {
auto error_handler_for(Status s) -> Handler {
    if (error_handlers().contains(s.code)) {
        return error_handlers().at(s.code);
    }
    if (error_page_renderer()) {
        return [s](const Request& req) -> Response { return error_page(req, s); };
    }
    return {};
}
} // namespace detail

auto middlewares() -> std::vector<Middleware>& {
    static std::vector<Middleware> mws;
    return mws;
}

void use(Middleware mw) {
    middlewares().push_back(std::move(mw));
}

void clear_middlewares() {
    middlewares().clear();
}

auto dispatch(const Request& req, const Handler& handler, const std::vector<Middleware>& guards) -> Response {
    const auto& global = middlewares();
    const std::size_t total = guards.size() + global.size();
    if (total == 0) {
        return handler(req);
    }
    if (guards.size() == 1 && global.empty()) {
        const Next next = [&handler, &req] -> Response { return handler(req); };
        return guards.front()(req, next);
    }
    if (guards.empty() && global.size() == 1) {
        const Next next = [&handler, &req] -> Response { return handler(req); };
        return global.front()(req, next);
    }
    std::array<const Middleware*, 16> stack_buf{};
    std::vector<const Middleware*> heap_buf;
    const Middleware** ptr = stack_buf.data();
    if (total > stack_buf.size()) {
        heap_buf.resize(total);
        ptr = heap_buf.data();
    }
    std::size_t pos = 0;
    for (const auto& g : guards) {
        ptr[pos++] = &g;
    }
    for (const auto& mw : global) {
        ptr[pos++] = &mw;
    }
    struct DispatchState {
        const Middleware* const* items;
        std::size_t count;
        std::size_t idx;
        const Handler* handler;
        const Request* req;
        Next* next;
    };
    Next next;
    DispatchState state{.items = ptr, .count = total, .idx = 0, .handler = &handler, .req = &req, .next = &next};
    next = [&state] -> Response {
        if (state.idx < state.count) {
            return (*state.items[state.idx++])(*state.req, *state.next);
        }
        return (*state.handler)(*state.req);
    };
    return next();
}

namespace detail {

auto error_response(const Request& req, Status s) -> Response {
    try {
        if (const auto handler = error_handler_for(s)) {
            return handler(req);
        }
    } catch (const std::exception& e) {
        revet::detail::report("Error in the error page", e.what());
    } catch (...) {
        revet::detail::report("Error in the error page: unknown exception");
    }
    auto resp = to_response(std::format("{} {}", s.code, s.text));
    resp.status = s;
    return resp;
}

auto internal_error_response(const Request& req) -> Response {
    return error_response(req, status::internal_error);
}

auto run_async_handler(std::shared_ptr<const Request> req, AsyncHandler handler, Response from_pipeline)
    -> Task<Response> {
    Response resp;
    try {
        resp = co_await handler(*req);
    } catch (const std::exception& e) {
        revet::detail::report("Error handling request", e.what());
        resp = internal_error_response(*req);
    } catch (...) {
        revet::detail::report("Error handling request: unknown exception");
        resp = internal_error_response(*req);
    }
    for (const auto& [k, v] : from_pipeline.cookies.data) {
        resp.cookies.data.try_emplace(k, v);
    }
    for (const auto& [k, v] : from_pipeline.headers.data) {
        resp.headers.data.try_emplace(k, v);
    }
    co_return resp;
}

} // namespace detail

void dispatch_async(std::shared_ptr<const Request> req, const AsyncHandler& handler,
                    const std::vector<Middleware>& guards, std::function<void(const Response&)> done) {
    bool reached = false;
    std::string scoped_user;
    Response from_pipeline;
    try {
        const Handler sentinel = [&reached, &scoped_user](const Request&) -> Response {
            reached = true;
            scoped_user = Context::current().user;
            return {};
        };
        from_pipeline = dispatch(*req, sentinel, guards);
    } catch (const std::exception& e) {
        revet::detail::report("Error handling request", e.what());
        done(detail::internal_error_response(*req));
        return;
    } catch (...) {
        revet::detail::report("Error handling request: unknown exception");
        done(detail::internal_error_response(*req));
        return;
    }
    if (!reached) {
        done(from_pipeline);
        return;
    }
    struct UserRestore {
        std::string prev;
        explicit UserRestore(std::string u) noexcept : prev(std::exchange(Context::current().user, std::move(u))) {}
        UserRestore(const UserRestore&) = delete;
        auto operator=(const UserRestore&) -> UserRestore& = delete;
        UserRestore(UserRestore&&) = delete;
        auto operator=(UserRestore&&) -> UserRestore& = delete;
        ~UserRestore() {
            Context::current().user = std::move(prev);
        }
    };
    const UserRestore restore(std::move(scoped_user));
    const detail::LeaseOwnerScope lease_scope(detail::new_lease_owner());
    detail::run_async_handler(std::move(req), handler, std::move(from_pipeline))
        .start([done = std::move(done)](const Response& resp) -> void { done(resp); });
}

namespace detail {

void check_routes(const std::vector<Route>& routes) {
    for (const auto& r : routes) {
        const std::array<std::pair<const char*, bool>, 5> both{{
            {"GET", r.get && r.async_get},
            {"POST", r.post && r.async_post},
            {"PUT", r.put && r.async_put},
            {"DELETE", r.del && r.async_del},
            {"PATCH", r.patch && r.async_patch},
        }};
        for (const auto& [method, clash] : both) {
            if (clash) {
                throw StartupError(std::format("route {} has both a sync and an async {} handler", r.path, method), 1);
            }
        }
    }
}

void register_static_css_route(std::vector<Route>& out) {
    const auto& url = html::detail::static_css_url();
    if (url.empty() || html::detail::all_css_block().empty()) {
        return;
    }
    Route r;
    r.path = url;
    r.get = [](const Request& req) -> Response {
        return serve_static_asset(req, html::detail::all_css_block(), "text/css; charset=utf-8",
                                  "public, max-age=31536000, immutable");
    };
    out.push_back(std::move(r));
    html::detail::external_css_enabled() = true;
}

RouteIndex::RouteIndex(const std::vector<Route>& routes) : count_(routes.size()), sig_(signature_of(routes)) {
    std::size_t static_count = 0;
    for (const auto& r : routes) {
        static_count += r.path.contains(':') ? 0 : 1;
    }
    static_slots_.assign(std::bit_ceil((static_count * 2) + 1), StaticSlot{});
    for (std::size_t i = 0; i < routes.size(); ++i) {
        const std::string_view p = routes[i].path;
        if (!p.contains(':')) {
            static_insert(p, i);
            continue;
        }
        CompiledParamRoute cr;
        cr.route_index = i;
        std::size_t pos = 0;
        std::size_t seg_idx = 0;
        while (true) {
            const std::size_t slash = p.find('/', pos);
            const auto seg = (slash == std::string_view::npos) ? p.substr(pos) : p.substr(pos, slash - pos);
            if (seg_idx < kMaxInlineSegs) {
                if (seg.starts_with(':')) {
                    cr.params.emplace_back(static_cast<std::uint8_t>(seg_idx), seg.substr(1));
                } else {
                    ++cr.literal_count;
                    cr.literals.emplace_back(static_cast<std::uint8_t>(seg_idx), seg);
                }
            } else if (!seg.starts_with(':')) {
                ++cr.literal_count;
            }
            ++seg_idx;
            if (slash == std::string_view::npos) {
                break;
            }
            pos = slash + 1;
        }
        has_param_routes_ = true;
        if (seg_idx < kMaxInlineSegs) {
            std::stable_sort(cr.params.begin(), cr.params.end(),
                             [](const auto& a, const auto& b) noexcept -> bool { return a.second < b.second; });
            std::vector<std::pair<std::uint8_t, std::string_view>> dedup;
            dedup.reserve(cr.params.size());
            for (std::size_t k = 0; k < cr.params.size(); ++k) {
                if (k + 1 < cr.params.size() && cr.params[k].second == cr.params[k + 1].second) {
                    continue;
                }
                dedup.push_back(cr.params[k]);
            }
            cr.params = std::move(dedup);
            // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-constant-array-index)
            by_depth_[seg_idx].push_back(std::move(cr));
        } else {
            overflow_routes_.push_back(std::move(cr));
        }
    }
    const auto by_specificity = [](const CompiledParamRoute& a, const CompiledParamRoute& b) noexcept -> bool {
        return a.literal_count > b.literal_count;
    };
    for (auto& bucket : by_depth_) {
        if (bucket.size() > 1) {
            std::stable_sort(bucket.begin(), bucket.end(), by_specificity);
        }
    }
    if (overflow_routes_.size() > 1) {
        std::stable_sort(overflow_routes_.begin(), overflow_routes_.end(), by_specificity);
    }
    for (std::size_t depth = 0; depth < by_depth_.size(); ++depth) {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-constant-array-index)
        build_filter(by_depth_[depth], filters_[depth], depth);
    }
}

auto RouteIndex::find(const std::vector<Route>& routes, std::string_view path, ParamMap& out_params,
                      Params mode) const -> const Route* {
    if (const std::size_t at = static_find(path); at != k_no_route) {
        out_params.data.clear();
        if (mode == Params::borrowed) {
            out_params.few_count = 0;
            out_params.views.clear();
        }
        return &routes[at];
    }
    if (!has_param_routes_) {
        if (mode == Params::borrowed) {
            forget_borrowed(out_params);
        }
        return nullptr;
    }
    return find_param(routes, path, out_params, mode);
}

auto RouteIndex::find_param(const std::vector<Route>& routes, std::string_view path, ParamMap& out_params,
                            Params mode) const -> const Route* {
    if (mode == Params::borrowed) {
        forget_borrowed(out_params);
    } else {
        out_params.few_count = 0;
    }
    std::array<std::string_view, kMaxInlineSegs> segs{};
    std::size_t n_segs = 0;
    bool overflow = false;
    bool has_escape = false;
    {
        const char* const base = path.data();
        std::size_t start = 0;
        // NOLINTBEGIN(cppcoreguidelines-pro-bounds-pointer-arithmetic,cppcoreguidelines-pro-bounds-constant-array-index)
        for (std::size_t i = 0;; ++i) {
            if (i == path.size() || base[i] == '/') {
                if (n_segs == segs.size()) {
                    overflow = true;
                    break;
                }
                segs[n_segs++] = std::string_view(base + start, i - start);
                if (i == path.size()) {
                    break;
                }
                start = i + 1;
            } else {
                has_escape |= base[i] == '%';
            }
        }
        // NOLINTEND(cppcoreguidelines-pro-bounds-pointer-arithmetic,cppcoreguidelines-pro-bounds-constant-array-index)
    }
    if (overflow || n_segs >= kMaxInlineSegs) {
        for (const auto& cr : overflow_routes_) {
            if (match_route(routes[cr.route_index].path, path, out_params)) {
                return &routes[cr.route_index];
            }
        }
        return nullptr;
    }
    // NOLINTBEGIN(cppcoreguidelines-pro-bounds-constant-array-index,cppcoreguidelines-pro-bounds-avoid-unchecked-container-access)
    const auto& bucket = by_depth_[n_segs];
    const auto try_route = [&](const CompiledParamRoute& cr) -> const Route* {
        for (const auto& [idx, lit] : cr.literals) {
            if (segs[idx] != lit) {
                return nullptr;
            }
        }
        out_params.few_count = 0;
        if (cr.params.empty()) {
            out_params.data.clear();
            if (mode == Params::borrowed) {
                out_params.views.clear();
            }
            return &routes[cr.route_index];
        }
        if (mode == Params::borrowed) {
            out_params.data.clear();
            out_params.views.clear();
            const bool in_place = cr.params.size() <= out_params.few.size();
            if (!in_place) {
                out_params.views.reserve(cr.params.size());
            }
            for (const auto& [idx, name] : cr.params) {
                const std::string_view v = segs[idx];
                if (has_escape && v.contains('%')) {
                    out_params.data.emplace(std::string(name), sanitize::url_decode_path(v));
                } else if (in_place) {
                    out_params.few[out_params.few_count++] = {name, v};
                } else {
                    out_params.views.emplace_back(name, v);
                }
            }
            return &routes[cr.route_index];
        }
        std::vector<std::string> keys;
        std::vector<std::string> vals;
        keys.reserve(cr.params.size());
        vals.reserve(cr.params.size());
        for (const auto& [idx, name] : cr.params) {
            const std::string_view v = segs[idx];
            keys.emplace_back(name);
            vals.push_back(has_escape && v.contains('%') ? sanitize::url_decode_path(v) : std::string(v));
        }
        out_params.data.replace(std::move(keys), std::move(vals));
        return &routes[cr.route_index];
    };
    const Filter& filter = filters_[n_segs];
    if (filter.seg == Filter::k_none) {
        for (const auto& cr : bucket) {
            if (const Route* r = try_route(cr)) {
                return r;
            }
        }
        return nullptr;
    }
    const Filter::Group group = filter.find(segs[filter.seg]);
    const std::vector<std::uint32_t>& at_routes = filter.routes;
    std::uint32_t e = group.begin;
    std::uint32_t w = filter.wild_begin;
    const auto w_end = static_cast<std::uint32_t>(filter.routes.size());
    while (e < group.end || w < w_end) {
        const bool take_exact = w == w_end || (e < group.end && at_routes[e] < at_routes[w]);
        const std::uint32_t at = take_exact ? at_routes[e++] : at_routes[w++];
        if (const Route* r = try_route(bucket[at])) {
            return r;
        }
    }
    return nullptr;
    // NOLINTEND(cppcoreguidelines-pro-bounds-constant-array-index,cppcoreguidelines-pro-bounds-avoid-unchecked-container-access)
}

auto RouteIndex::signature_of(const std::vector<Route>& routes) noexcept -> std::uint64_t {
    __extension__ using Wide = unsigned __int128;
    constexpr std::uint64_t k_a = 0x9e3779b97f4a7c15ULL;
    constexpr std::uint64_t k_b = 0xbf58476d1ce4e5b9ULL;
    const auto fold = [](std::uint64_t x, std::uint64_t y) noexcept -> std::uint64_t {
        const Wide m = static_cast<Wide>(x) * y;
        return static_cast<std::uint64_t>(m) ^ static_cast<std::uint64_t>(m >> 64U);
    };
    // NOLINTBEGIN(cppcoreguidelines-pro-bounds-pointer-arithmetic,cppcoreguidelines-pro-type-reinterpret-cast)
    const auto load8 = [](const char* p) noexcept -> std::uint64_t {
        std::uint64_t w = 0;
        std::memcpy(&w, p, sizeof(w));
        return w;
    };
    const auto load4 = [](const char* p) noexcept -> std::uint64_t {
        std::uint32_t w = 0;
        std::memcpy(&w, p, sizeof(w));
        return w;
    };
    std::uint64_t h = k_a ^ routes.size();
    for (const auto& r : routes) {
        const char* p = r.path.data();
        std::size_t n = r.path.size();
        std::uint64_t one = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(p)) ^ k_a;
        const std::uint64_t len = static_cast<std::uint64_t>(n) ^ k_b;
        while (n > 16) {
            one = fold(load8(p) ^ one, load8(p + 8) ^ k_b);
            p += 16;
            n -= 16;
        }
        std::uint64_t lo = 0;
        std::uint64_t hi = 0;
        if (n >= 8) {
            lo = load8(p);
            hi = load8(p + n - 8);
        } else if (n >= 4) {
            lo = load4(p);
            hi = load4(p + n - 4);
        } else if (n > 0) {
            lo = (static_cast<std::uint64_t>(static_cast<unsigned char>(p[0])) << 16U) |
                 (static_cast<std::uint64_t>(static_cast<unsigned char>(p[n / 2])) << 8U) |
                 static_cast<std::uint64_t>(static_cast<unsigned char>(p[n - 1]));
        }
        one = fold(lo ^ one, hi ^ len);
        h = std::rotl(h, 23) + fold(one ^ k_b, len);
    }
    // NOLINTEND(cppcoreguidelines-pro-bounds-pointer-arithmetic,cppcoreguidelines-pro-type-reinterpret-cast)
    return h;
}

// NOLINTBEGIN(cppcoreguidelines-pro-bounds-avoid-unchecked-container-access)
auto RouteIndex::static_find(std::string_view path) const noexcept -> std::size_t {
    const std::uint64_t h = std::hash<std::string_view>{}(path);
    const std::size_t mask = static_slots_.size() - 1;
    for (std::size_t i = h & mask;; i = (i + 1) & mask) {
        const StaticSlot& slot = static_slots_[i];
        if (slot.route == k_no_route) {
            return k_no_route;
        }
        if (slot.hash == h && slot.path == path) {
            return slot.route;
        }
    }
}

void RouteIndex::static_insert(std::string_view path, std::size_t route) noexcept {
    const std::uint64_t h = std::hash<std::string_view>{}(path);
    const std::size_t mask = static_slots_.size() - 1;
    for (std::size_t i = h & mask;; i = (i + 1) & mask) {
        StaticSlot& slot = static_slots_[i];
        if (slot.route == k_no_route) {
            slot = {.hash = h, .path = path, .route = route};
            return;
        }
        if (slot.hash == h && slot.path == path) {
            return;
        }
    }
}

auto RouteIndex::Filter::find(std::string_view literal) const noexcept -> Group {
    const std::uint64_t h = hash_of(literal);
    const std::size_t mask = groups.size() - 1;
    for (std::size_t i = h & mask;; i = (i + 1) & mask) {
        const Group& g = groups[i];
        if (g.begin == g.end) {
            return {};
        }
        if (g.hash == h && g.literal == literal) {
            return g;
        }
    }
}

void RouteIndex::build_filter(const std::vector<CompiledParamRoute>& bucket, Filter& out, std::size_t depth) {
    if (bucket.size() < Filter::k_min_routes) {
        return;
    }
    std::size_t best_seg = Filter::k_none;
    std::size_t best_distinct = 1;
    for (std::size_t seg = 0; seg < depth; ++seg) {
        std::vector<std::string_view> lits;
        for (const auto& cr : bucket) {
            for (const auto& [idx, lit] : cr.literals) {
                if (idx == seg) {
                    lits.push_back(lit);
                }
            }
        }
        std::ranges::sort(lits);
        const auto dup = std::ranges::unique(lits);
        const auto distinct = static_cast<std::size_t>(std::ranges::distance(lits.begin(), dup.begin()));
        if (distinct > best_distinct) {
            best_distinct = distinct;
            best_seg = seg;
        }
    }
    if (best_seg == Filter::k_none) {
        return;
    }
    out.seg = best_seg;
    std::vector<std::pair<std::optional<std::string_view>, std::uint32_t>> keyed;
    keyed.reserve(bucket.size());
    for (std::uint32_t at = 0; at < bucket.size(); ++at) {
        const auto& lits = bucket[at].literals;
        const auto lit = std::ranges::find(lits, best_seg, [](const auto& l) -> std::size_t { return l.first; });
        keyed.emplace_back(lit != lits.end() ? std::optional(lit->second) : std::nullopt, at);
    }
    std::ranges::sort(keyed, [](const auto& a, const auto& b) noexcept -> bool {
        if (a.first.has_value() != b.first.has_value()) {
            return a.first.has_value();
        }
        if (a.first != b.first) {
            return *a.first < *b.first;
        }
        return a.second < b.second;
    });
    out.groups.assign(std::bit_ceil((best_distinct * 2) + 1), Filter::Group{});
    const std::size_t mask = out.groups.size() - 1;
    out.routes.reserve(keyed.size());
    out.wild_begin = static_cast<std::uint32_t>(keyed.size());
    for (std::size_t i = 0; i < keyed.size();) {
        if (!keyed[i].first) {
            out.wild_begin = static_cast<std::uint32_t>(i);
            for (; i < keyed.size(); ++i) {
                out.routes.push_back(keyed[i].second);
            }
            break;
        }
        const std::string_view literal = *keyed[i].first;
        Filter::Group g{.hash = Filter::hash_of(literal),
                        .literal = literal,
                        .begin = static_cast<std::uint32_t>(out.routes.size()),
                        .end = 0};
        for (; i < keyed.size() && keyed[i].first == literal; ++i) {
            out.routes.push_back(keyed[i].second);
        }
        g.end = static_cast<std::uint32_t>(out.routes.size());
        std::size_t cell = g.hash & mask;
        while (out.groups[cell].begin != out.groups[cell].end) {
            cell = (cell + 1) & mask;
        }
        out.groups[cell] = g;
    }
}
// NOLINTEND(cppcoreguidelines-pro-bounds-avoid-unchecked-container-access)

auto route_pin() -> std::atomic<const RoutePin*>& {
    static std::atomic<const RoutePin*> pin{nullptr};
    return pin;
}

auto shared_route_index(const std::vector<Route>& all_routes) -> std::shared_ptr<const RouteIndex> {
    static std::mutex idx_mu;
    static const std::vector<Route>* global_vec = nullptr;
    static std::shared_ptr<const RouteIndex> global_idx;
    const std::scoped_lock lk(idx_mu);
    if (global_vec != &all_routes || !global_idx || !global_idx->matches_source(all_routes)) {
        global_idx = std::make_shared<const RouteIndex>(all_routes);
        global_vec = &all_routes;
    }
    return global_idx;
}

auto find_route_with(const std::vector<Route>& all_routes, std::string_view path, ParamMap& out_params,
                     RouteIndex::Params mode) -> const Route* {
    if (const RoutePin* pin = route_pin().load(std::memory_order_acquire);
        pin != nullptr && pin->routes == &all_routes) {
        return pin->index->find(all_routes, path, out_params, mode);
    }
    struct Slot {
        const std::vector<Route>* vec = nullptr;
        std::shared_ptr<const RouteIndex> idx;
    };
    thread_local Slot tls;
    if (tls.vec == &all_routes && tls.idx && tls.idx->matches_source(all_routes)) {
        return tls.idx->find(all_routes, path, out_params, mode);
    }
    std::shared_ptr<const RouteIndex> active = shared_route_index(all_routes);
    tls.vec = &all_routes;
    tls.idx = active;
    return active->find(all_routes, path, out_params, mode);
}

} // namespace detail

auto find_route(const std::vector<Route>& all_routes, std::string_view path, ParamMap& out_params) -> const Route* {
    return detail::find_route_with(all_routes, path, out_params, detail::RouteIndex::Params::owned);
}

namespace api {

auto error(Status s, std::string_view msg) -> Response {
    std::string body = R"({"error":)";
    revet::json::append_quoted(body, msg);
    body += '}';
    return {.body = std::move(body), .content_type = "application/json", .status = s};
}

auto bearer(std::function<bool(std::string_view)> verify) -> Middleware {
    return [v = std::move(verify)](const Request& req, const Next& next) -> Response {
        const std::string_view auth = req.headers.get_view("authorization");
        if (auth.size() <= 7 || !detail::ascii_iequals(auth.substr(0, 7), "bearer ")) {
            return api::error(status::unauthorized, "missing token");
        }
        if (!v(auth.substr(7))) {
            return api::error(status::unauthorized, "invalid token");
        }
        return next();
    };
}

auto bearer_static(std::string expected) -> Middleware {
    return bearer([e = std::move(expected)](std::string_view tok) -> bool {
        if (e.empty()) {
            return false;
        }
        return web::crypto::secure_eq(tok, e);
    });
}

} // namespace api

} // namespace web

namespace web::detail {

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

namespace uploads {

namespace detail {

void remove_all_files(const std::vector<web::UploadedFile>& files) {
    for (const auto& f : files) {
        std::error_code ec;
        std::filesystem::remove(f.path, ec);
    }
}

auto atomic_move(const std::filesystem::path& from, const std::filesystem::path& to) -> bool {
    std::error_code ec;
    std::filesystem::rename(from, to, ec);
    if (!ec) {
        return true;
    }
    auto tmpl = (to.parent_path() / ".revet_upload_tmp_XXXXXX").string();
    const int fd = ::mkstemp(tmpl.data());
    if (fd < 0) {
        return false;
    }
    ::close(fd);
    const std::filesystem::path tmp(tmpl);
    std::filesystem::copy_file(from, tmp, std::filesystem::copy_options::overwrite_existing, ec);
    if (ec) {
        std::filesystem::remove(tmp, ec);
        return false;
    }
    std::filesystem::rename(tmp, to, ec);
    if (ec) {
        std::filesystem::remove(tmp, ec);
        return false;
    }
    std::error_code rm_ec;
    std::filesystem::remove(from, rm_ec);
    if (rm_ec) {
        web::log::warn("upload: failed to remove staging file {}: {}", from.string(), rm_ec.message());
    }
    return true;
}

auto claim_name(const std::filesystem::path& wanted) -> std::optional<std::filesystem::path> {
    const auto stem = wanted.stem().string();
    const auto ext = wanted.extension().string();
    constexpr int k_numbered = 100;
    auto path = wanted;
    for (int i = 1; i <= k_numbered + 10; ++i) {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg,*-signed-bitwise): POSIX open
        const int fd = ::open(path.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
        if (fd >= 0) {
            ::close(fd);
            return path;
        }
        if (errno != EEXIST) {
            return std::nullopt;
        }
        const auto suffix = i < k_numbered ? std::to_string(i) : web::crypto::random_hex(8);
        path = wanted.parent_path() / std::format("{}_{}{}", stem, suffix, ext);
    }
    return std::nullopt;
}

auto validate_dir(const std::filesystem::path& dir, const std::filesystem::path& project_root) -> bool {
    std::error_code ec;
    const auto canon = std::filesystem::canonical(dir, ec);
    if (ec) {
        return false;
    }
    if (!std::filesystem::is_directory(canon, ec) || ec) {
        return false;
    }
    const auto perms = std::filesystem::status(canon, ec).permissions();
    if (ec) {
        return false;
    }
    if ((perms & std::filesystem::perms::others_read) != std::filesystem::perms::none) {
        return false;
    }
    const auto root = std::filesystem::canonical(project_root, ec);
    if (ec) {
        return false;
    }
    auto root_s = root.string();
    if (root_s.back() != '/') {
        root_s += '/';
    }
    const auto canon_s = canon.string();
    return canon_s == root_s.substr(0, root_s.size() - 1) || canon_s.starts_with(root_s);
}

} // namespace detail

auto magic_bytes(std::vector<web::FileType> allowed) -> FileValidator {
    return [allowed = std::move(allowed)](web::UploadedFile& f) -> bool {
        f.detected_type = web::detail::detect_type(f.path);
        return std::ranges::contains(allowed, f.detected_type);
    };
}

auto max_size(std::uintmax_t bytes) -> FileValidator {
    return [bytes](web::UploadedFile& f) -> bool {
        std::error_code ec;
        return std::filesystem::file_size(f.path, ec) <= bytes && !ec;
    };
}

auto allow(AllowConfig cfg) -> web::Middleware {
    return [cfg = std::move(cfg)](const web::Request& req, const web::Next& next) -> web::Response {
        auto& files = web::Context::current().files;
        if (files.empty()) {
            return next();
        }

        std::error_code cwd_ec;
        const auto root = cfg.project_root.empty() ? std::filesystem::current_path(cwd_ec) : cfg.project_root;
        if (cwd_ec || !detail::validate_dir(cfg.validated_dir, root)) {
            detail::remove_all_files(files);
            files.clear();
            req.files.clear();
            return {.status = web::status::internal_error};
        }

        for (auto& file : files) {
            if (file.validated_dir.empty()) {
                file.validated_dir = cfg.validated_dir;
            }

            if (cfg.check_magic) {
                file.detected_type = web::detail::detect_type(file.path);
                if (!cfg.types.empty() && !std::ranges::contains(cfg.types, file.detected_type)) {
                    detail::remove_all_files(files);
                    files.clear();
                    req.files.clear();
                    return {.status = web::status::unprocessable_entity};
                }
            }

            if (!std::ranges::all_of(cfg.validators, [&](const auto& v) -> bool { return v(file); })) {
                detail::remove_all_files(files);
                files.clear();
                req.files.clear();
                return {.status = web::status::unprocessable_entity};
            }

            auto dest = file.validated_dir / file.path.filename();
            const auto claimed = detail::claim_name(dest);
            if (!claimed || !detail::atomic_move(file.path, *claimed)) {
                if (claimed) {
                    std::error_code ec;
                    std::filesystem::remove(*claimed, ec);
                }
                detail::remove_all_files(files);
                files.clear();
                req.files.clear();
                return {.status = web::status::internal_error};
            }
            dest = *claimed;
            file.filename = dest.filename().string();
            file.path = std::move(dest);
        }

        req.files = files;
        return next();
    };
}

} // namespace uploads
