// Output, processes, files, hashes and framework location.
#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <climits>
#include <csignal>
#include <mutex>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <map>
#include <poll.h>
#include <ranges>
#include <spawn.h>
#include <sstream>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

#include "cli.hpp"

#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif

extern char** environ; // NOLINT(cppcoreguidelines-avoid-non-const-global-variables): defined by POSIX

namespace revet::cli {

// ── Output ──────────────────────────────────────────────────────────────────

namespace {
void line_out(std::string_view a, std::string_view b = {}, std::string_view c = {}) {
    std::string s;
    s.reserve(a.size() + b.size() + c.size() + 1);
    s.append(a).append(b).append(c).push_back('\n');
    (void)std::fwrite(s.data(), 1, s.size(), stdout);
}
} // namespace

void rule(std::string_view s) {
    line_out(k_bold_cyan, "── " + std::string(s) + " ──", k_reset);
}
void info(std::string_view s) {
    line_out(s);
}
void dim(std::string_view s) {
    line_out(k_dim, s, k_reset);
}
void ok(std::string_view s) {
    line_out(k_green, "✔ " + std::string(s), k_reset);
}

void err(std::string_view s) {
    (void)std::fflush(stdout);
    std::string line = std::string(k_red) + "ERROR: " + std::string(s) + std::string(k_reset) + "\n";
    (void)std::fwrite(line.data(), 1, line.size(), stderr);
}

void fail(std::string_view s) {
    err(s);
    std::exit(1);
}

auto expand_tabs(std::string_view s, int width) -> std::string {
    std::string out;
    int col = 0;
    for (const char c : s) {
        if (c == '\t') {
            const int n = width - (col % width);
            out.append(static_cast<size_t>(n), ' ');
            col += n;
        } else {
            out.push_back(c);
            col = (c == '\n' || c == '\r') ? 0 : col + 1;
        }
    }
    return out;
}

void clear_screen() {
    (void)std::fputs("\033[H\033[2J\033[3J", stdout);
    (void)std::fflush(stdout);
}

// ── Processes ───────────────────────────────────────────────────────────────

namespace {

// The current environment with `overrides` ("KEY=VALUE") added or replacing entries.
auto merged_env(const std::vector<std::string>& overrides) -> std::vector<std::string> {
    auto key_of = [](std::string_view kv) -> std::string_view { return kv.substr(0, kv.find('=')); };
    auto keys = overrides | std::views::transform(key_of);
    auto not_overridden = [&](std::string_view entry) -> bool { return !std::ranges::contains(keys, key_of(entry)); };
    // environ is a null-terminated array of "KEY=VALUE".
    auto env = std::views::iota(environ) | std::views::take_while([](char** e) -> bool { return *e != nullptr; }) |
               std::views::transform([](char** e) -> std::string_view { return *e; }) |
               std::views::filter(not_overridden) | std::ranges::to<std::vector<std::string>>();
    env.insert(env.end(), overrides.begin(), overrides.end());
    return env;
}

auto c_array(std::vector<std::string>& v) -> std::vector<char*> {
    auto out = v | std::views::transform([](std::string& s) -> char* { return s.data(); }) |
               std::ranges::to<std::vector<char*>>();
    out.push_back(nullptr);
    return out;
}

auto make_cloexec_pipe(std::array<int, 2>& fds) -> bool {
    if (pipe(fds.data()) != 0) {
        return false;
    }
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): POSIX fcntl
    if (fcntl(fds.at(0), F_SETFD, FD_CLOEXEC) != 0 || fcntl(fds.at(1), F_SETFD, FD_CLOEXEC) != 0) {
        close(fds.at(0));
        close(fds.at(1));
        fds = {-1, -1};
        return false;
    }
    return true;
}

} // namespace

auto spawn(const std::vector<std::string>& argv, const SpawnOptions& opts) -> Child {
    Child child;
    if (argv.empty()) {
        return child;
    }

    std::array<int, 2> out_pipe = {-1, -1};
    std::array<int, 2> err_pipe = {-1, -1};
    if (opts.out == Io::Pipe && !make_cloexec_pipe(out_pipe)) {
        return child;
    }
    if (opts.err == Io::Pipe && !make_cloexec_pipe(err_pipe)) {
        if (out_pipe.at(0) >= 0) {
            close(out_pipe.at(0));
            close(out_pipe.at(1));
        }
        return child;
    }

    posix_spawn_file_actions_t actions{};
    posix_spawn_file_actions_init(&actions);
    const auto route = [&](Io io, int fd, const std::array<int, 2>& pipe_fds) -> void {
        if (io == Io::Null) {
            posix_spawn_file_actions_addopen(&actions, fd, "/dev/null", fd == 0 ? O_RDONLY : O_WRONLY, 0);
        } else if (io == Io::Pipe) {
            if (pipe_fds.at(1) != fd) {
                posix_spawn_file_actions_adddup2(&actions, pipe_fds.at(1), fd);
                posix_spawn_file_actions_addclose(&actions, pipe_fds.at(1));
            }
            if (pipe_fds.at(0) != fd) {
                posix_spawn_file_actions_addclose(&actions, pipe_fds.at(0));
            }
        }
    };
    route(opts.in, 0, {-1, -1}); // stdin is never piped
    route(opts.out, 1, out_pipe);
    route(opts.err, 2, err_pipe);
    const std::string cwd = opts.cwd.string();
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations" // macOS 26 renamed it; Linux has only the _np name
    if (!cwd.empty()) {
        posix_spawn_file_actions_addchdir_np(&actions, cwd.c_str());
    }
#pragma clang diagnostic pop

    posix_spawnattr_t attr{};
    posix_spawnattr_init(&attr);
    // POSIX declares the spawn flags as int constants and the attribute as short.
    // NOLINTBEGIN(bugprone-signed-bitwise,hicpp-signed-bitwise)
    short flags = POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETSIGMASK;
    if (opts.new_session) {
        flags |= POSIX_SPAWN_SETSID;
    }
    // NOLINTEND(bugprone-signed-bitwise,hicpp-signed-bitwise)
    posix_spawnattr_setflags(&attr, flags);
    sigset_t none{};
    sigset_t defaults{};
    sigemptyset(&none);
    posix_spawnattr_setsigmask(&attr, &none);
    sigemptyset(&defaults);
    sigaddset(&defaults, SIGINT);
    sigaddset(&defaults, SIGTERM);
    sigaddset(&defaults, SIGPIPE);
    posix_spawnattr_setsigdefault(&attr, &defaults);

    std::vector<std::string> args = argv;
    std::vector<std::string> env = merged_env(opts.env);
    auto c_args = c_array(args);
    auto c_env = c_array(env);
    pid_t pid = -1;
    const int rc = posix_spawnp(&pid, c_args.at(0), &actions, &attr, c_args.data(), c_env.data());
    posix_spawn_file_actions_destroy(&actions);
    posix_spawnattr_destroy(&attr);

    if (out_pipe.at(1) >= 0) {
        close(out_pipe.at(1));
    }
    if (err_pipe.at(1) >= 0) {
        close(err_pipe.at(1));
    }
    if (rc != 0) {
        if (out_pipe.at(0) >= 0) {
            close(out_pipe.at(0));
        }
        if (err_pipe.at(0) >= 0) {
            close(err_pipe.at(0));
        }
        return child;
    }
    child.pid = pid;
    child.out_fd = out_pipe.at(0);
    child.err_fd = err_pipe.at(0);
    return child;
}

auto wait_child(pid_t pid) -> int {
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) {
            return -1;
        }
    }
    if (WIFEXITED(status)) {
        return WEXITSTATUS(status);
    }
    if (WIFSIGNALED(status)) {
        return 128 + WTERMSIG(status);
    }
    return -1;
}

namespace {
// Children of run(), each the leader of its own process group so that a timeout can kill all of it. Ctrl-C reaches
// only the terminal's group, so it is passed on to these.
constinit std::array<std::atomic<pid_t>, 64> running_children{}; // NOLINT(*-avoid-non-const-global-variables)

extern "C" void on_stop_signal(int sig) {
    signal_running_children(sig);
    // Then die of it as if it had not been handled. It is delivered when this handler returns.
    (void)std::signal(sig, SIG_DFL);
    (void)std::raise(sig);
}

// Leaves alone a signal that is ignored (a background job) or that the program handles itself (revet dev).
void install_stop_handlers() {
    static std::once_flag once;
    std::call_once(once, [] -> void {
        for (const int sig : {SIGINT, SIGTERM, SIGHUP}) {
            struct sigaction now {};
            if (sigaction(sig, nullptr, &now) == 0 && now.sa_handler == SIG_DFL) {
                struct sigaction sa {};
                sa.sa_handler = on_stop_signal;
                sigemptyset(&sa.sa_mask);
                sigaction(sig, &sa, nullptr);
            }
        }
    });
}

// Holds back the stop signals on this thread, so that none arrives between starting a child and listing it.
class HoldStopSignals {
public:
    HoldStopSignals() {
        sigset_t stop{};
        sigemptyset(&stop);
        for (const int sig : {SIGINT, SIGTERM, SIGHUP}) {
            sigaddset(&stop, sig);
        }
        pthread_sigmask(SIG_BLOCK, &stop, &old_);
    }
    ~HoldStopSignals() {
        pthread_sigmask(SIG_SETMASK, &old_, nullptr);
    }
    HoldStopSignals(const HoldStopSignals&) = delete;
    auto operator=(const HoldStopSignals&) -> HoldStopSignals& = delete;
    HoldStopSignals(HoldStopSignals&&) = delete;
    auto operator=(HoldStopSignals&&) -> HoldStopSignals& = delete;

private:
    sigset_t old_{};
};

void list_child(pid_t pid) {
    for (auto& slot : running_children) {
        if (pid_t none = 0; slot.compare_exchange_strong(none, pid)) {
            return;
        }
    }
}
void unlist_child(pid_t pid) {
    for (auto& slot : running_children) {
        if (pid_t mine = pid; slot.compare_exchange_strong(mine, 0)) {
            return;
        }
    }
}
} // namespace

void signal_running_children(int sig) noexcept {
    for (const auto& slot : running_children) {
        if (const pid_t pid = slot.load(); pid > 0) {
            kill(-pid, sig);
        }
    }
}

auto run(const std::vector<std::string>& argv, const fs::path& cwd, int timeout_s,
         const std::stop_token& stop) -> Result {
    Result r;
    SpawnOptions opts;
    opts.cwd = cwd;
    opts.in = Io::Null;
    opts.out = Io::Pipe;
    opts.err = Io::Pipe;
    opts.new_session = true;
    install_stop_handlers();
    Child c;
    {
        const HoldStopSignals hold;
        c = spawn(argv, opts);
        if (c.pid > 0) {
            list_child(c.pid);
        }
    }
    if (c.pid < 0) {
        r.started = false;
        r.rc = -1;
        r.err = argv.empty() ? "" : argv.at(0) + ": cannot run";
        return r;
    }

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(timeout_s);
    std::array<pollfd, 2> fds = {
        {{.fd = c.out_fd, .events = POLLIN, .revents = 0}, {.fd = c.err_fd, .events = POLLIN, .revents = 0}}};
    std::array<std::string*, 2> sinks = {&r.out, &r.err};
    int open_fds = 2;
    bool timed_out = false;
    std::vector<char> buf(65536);
    constexpr int k_stop_poll_ms = 100; // how often a stoppable run checks its token
    while (open_fds > 0) {
        int wait_ms = -1;
        if (timeout_s > 0) {
            const auto left_ms =
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now())
                    .count();
            if (left_ms <= 0) {
                timed_out = true;
                break;
            }
            wait_ms = static_cast<int>(std::min<long long>(left_ms, INT_MAX));
        }
        if (stop.stop_requested()) {
            timed_out = true;
            break;
        }
        if (stop.stop_possible()) {
            wait_ms = wait_ms < 0 ? k_stop_poll_ms : std::min(wait_ms, k_stop_poll_ms);
        }
        const int n = poll(fds.data(), fds.size(), wait_ms);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        for (size_t i = 0; i < fds.size(); ++i) {
            pollfd& f = fds.at(i);
            // NOLINTNEXTLINE(bugprone-signed-bitwise,hicpp-signed-bitwise): POSIX poll flags are int
            if (f.fd < 0 || (f.revents & (POLLIN | POLLHUP | POLLERR)) == 0) {
                continue;
            }
            const ssize_t got = read(f.fd, buf.data(), buf.size());
            if (got > 0) {
                sinks.at(i)->append(buf.data(), static_cast<size_t>(got));
            } else if (got == 0 || errno != EINTR) {
                close(f.fd);
                f.fd = -1;
                --open_fds;
            }
        }
    }
    if (timed_out) {
        kill(-c.pid, SIGKILL);
    }
    std::ranges::for_each(fds | std::views::filter([](const pollfd& f) -> bool { return f.fd >= 0; }),
                          [](const pollfd& f) -> void { close(f.fd); });
    r.rc = wait_child(c.pid);
    unlist_child(c.pid);
    if (timed_out) {
        r.rc = -1;
    }
    return r;
}

auto run_inherit(const std::vector<std::string>& argv, const fs::path& cwd) -> int {
    SpawnOptions opts;
    opts.cwd = cwd;
    const Child c = spawn(argv, opts);
    if (c.pid < 0) {
        return -1;
    }
    return wait_child(c.pid);
}

auto which(std::string_view name) -> std::optional<fs::path> {
    if (name.contains('/')) {
        fs::path p(name);
        std::error_code ec;
        if (fs::is_regular_file(p, ec) && access(p.c_str(), X_OK) == 0) {
            return p;
        }
        return std::nullopt;
    }
    const char* path = std::getenv("PATH");
    if (path == nullptr) {
        return std::nullopt;
    }
    auto candidates =
        std::string_view(path) | std::views::split(':') | std::views::transform([&](auto dir) -> fs::path {
            return fs::path(dir.empty() ? "." : std::string(std::string_view(dir))) / std::string(name);
        });
    const auto found = std::ranges::find_if(candidates, [](const fs::path& p) -> bool {
        std::error_code ec;
        return fs::is_regular_file(p, ec) && access(p.c_str(), X_OK) == 0;
    });
    if (found == candidates.end()) {
        return std::nullopt;
    }
    return *found;
}

auto cpu_count() -> unsigned {
    const unsigned n = std::thread::hardware_concurrency();
    return (n != 0U) ? n : 1;
}

// ── Files ───────────────────────────────────────────────────────────────────

auto read_file(const fs::path& p) -> std::optional<std::string> {
    const std::ifstream in(p, std::ios::binary);
    if (!in) {
        return std::nullopt;
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

void write_file(const fs::path& p, std::string_view content) {
    if (p.has_parent_path()) {
        std::error_code ec;
        fs::create_directories(p.parent_path(), ec);
    }
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    if (!out) {
        fail("cannot write " + p.string());
    }
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
    out.close();
    if (!out) {
        fail("failed writing " + p.string());
    }
}

auto split_lines_keepends(std::string_view s) -> std::vector<std::string> {
    if (s.empty()) {
        return {};
    }
    auto out =
        s | std::views::split('\n') |
        std::views::transform([](auto line) -> std::string { return std::string(std::string_view(line)) + '\n'; }) |
        std::ranges::to<std::vector<std::string>>();
    // split yields an empty piece after a trailing newline, and no newline ends an unterminated last line.
    if (s.back() == '\n') {
        out.pop_back();
    } else {
        out.back().pop_back();
    }
    return out;
}

auto strip(std::string_view s) -> std::string {
    constexpr std::string_view k_ws = " \t\n\r\f\v";
    const size_t b = s.find_first_not_of(k_ws);
    if (b == std::string_view::npos) {
        return {};
    }
    return std::string(s.substr(b, s.find_last_not_of(k_ws) - b + 1));
}

auto starts_with(std::string_view s, std::string_view prefix) -> bool {
    return s.starts_with(prefix);
}

auto join(const std::vector<std::string>& parts, std::string_view sep) -> std::string {
    if (parts.empty()) {
        return {};
    }
    return std::ranges::fold_left(parts | std::views::drop(1), parts.front(),
                                  [sep](std::string acc, const std::string& p) -> std::string {
                                      acc += sep;
                                      acc += p;
                                      return acc;
                                  });
}

auto replace_all(std::string s, std::string_view from, std::string_view to) -> std::string {
    if (from.empty()) {
        return s;
    }
    for (size_t at = s.find(from); at != std::string::npos; at = s.find(from, at + to.size())) {
        s.replace(at, from.size(), to);
    }
    return s;
}

auto is_hidden(const fs::directory_entry& e) -> bool {
    return e.path().filename().string().starts_with('.');
}

auto files_under(const fs::path& root,
                 const std::function<bool(const fs::directory_entry&)>& skip) -> std::vector<fs::path> {
    std::vector<fs::path> files;
    std::error_code ec;
    if (!fs::is_directory(root, ec)) {
        return files;
    }
    for (auto it = fs::recursive_directory_iterator(root, fs::directory_options::skip_permission_denied, ec);
         !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        const bool skipped = skip && skip(*it);
        if (it->is_directory(ec)) {
            if (skipped) {
                it.disable_recursion_pending();
            }
        } else if (!skipped && it->is_regular_file(ec)) {
            files.push_back(it->path());
        }
    }
    return files;
}

auto find_up(const fs::path& start, const std::function<bool(const fs::path&)>& pred) -> std::optional<fs::path> {
    for (fs::path d = start; !d.empty(); d = d.parent_path()) {
        if (pred(d)) {
            return d;
        }
        if (d == d.root_path()) {
            break;
        }
    }
    return std::nullopt;
}

// ── Validation ──────────────────────────────────────────────────────────────

auto is_valid_project_name(std::string_view name) -> bool {
    if (name.empty() || name == "." || name == "..") {
        return false;
    }
    return std::ranges::all_of(name, [](char c) -> bool {
        const auto u = static_cast<unsigned char>(c);
        return std::isalnum(u) != 0 || c == '.' || c == '_' || c == '-';
    });
}

auto is_valid_package_name(std::string_view name) -> bool {
    if (name.empty() || name.front() == '-' || name.front() == '.') {
        return false;
    }
    return std::ranges::all_of(name, [](char c) -> bool {
        const auto u = static_cast<unsigned char>(c);
        return std::isalnum(u) != 0 || c == '_' || c == '-' || c == '.' || c == '+';
    });
}

auto is_valid_package_version(std::string_view version) -> bool {
    if (version.empty() || version.front() == '-') {
        return false;
    }
    return std::ranges::all_of(version, [](char c) -> bool {
        const auto u = static_cast<unsigned char>(c);
        return std::isalnum(u) != 0 || c == '.' || c == '_' || c == '-' || c == '+' || c == '@' || c == '/';
    });
}

auto is_valid_package_ref(std::string_view ref) -> bool {
    const size_t slash = ref.find('/');
    if (slash == std::string_view::npos) {
        return is_valid_package_name(ref);
    }
    return is_valid_package_name(ref.substr(0, slash)) && is_valid_package_version(ref.substr(slash + 1));
}

auto is_valid_search_query(std::string_view query) -> bool {
    if (query.empty() || query.front() == '-') {
        return false;
    }
    return std::ranges::all_of(query, [](char c) -> bool {
        const auto u = static_cast<unsigned char>(c);
        return std::isalnum(u) != 0 || c == '_' || c == '-' || c == '.' || c == '+';
    });
}

// ── Hashes ──────────────────────────────────────────────────────────────────

// FNV-1a 64, as 16 hex digits: cache keys and directory names, not security.
auto hash_hex(std::string_view data) -> std::string {
    std::uint64_t h = 14695981039346656037ULL;
    for (const char c : data) {
        h ^= static_cast<unsigned char>(c);
        h *= 1099511628211ULL;
    }
    return std::format("{:016x}", h);
}

// ── Framework ───────────────────────────────────────────────────────────────

namespace {

auto executable_path() -> fs::path {
#ifdef __APPLE__
    uint32_t size = 0;
    _NSGetExecutablePath(nullptr, &size);
    std::string buf(size, '\0');
    if (_NSGetExecutablePath(buf.data(), &size) != 0) {
        return {};
    }
    buf.resize(std::strlen(buf.c_str()));
    return {buf};
#else
    std::error_code ec;
    return fs::read_symlink("/proc/self/exe", ec);
#endif
}

} // namespace

auto framework_dir() -> const fs::path& {
    static const fs::path dir = [] -> fs::path {
        if (const char* env = std::getenv("REVET_FRAMEWORK"); env && *env) {
            return {env};
        }
        std::error_code ec;
        const fs::path exe = fs::canonical(executable_path(), ec);
        // Installed: <framework>/prebuilt/bin/revet. Built in a checkout: <repo>/build/tools/revet.
        if (auto d = find_up(exe.parent_path(), [&](const fs::path& d) -> bool {
                return fs::is_regular_file(d / "template" / "CMakeLists.txt", ec);
            })) {
            return *d;
        }
#ifdef REVET_SOURCE_DIR
        // Built out of tree (build directory outside the checkout): the checkout it came from.
        return {REVET_SOURCE_DIR};
#else
        return exe.parent_path();
#endif
    }();
    return dir;
}

auto framework_version() -> const std::string& {
    static const std::string version = [] -> std::string {
        auto d = find_up(framework_dir(), [](const fs::path& d) -> bool { return fs::exists(d / "VERSION"); });
        auto v = d ? read_file(*d / "VERSION") : std::nullopt;
        return v ? strip(*v) : std::string("unknown");
    }();
    return version;
}

} // namespace revet::cli
