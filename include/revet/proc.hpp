#pragma once
// Safe subprocess runner built on posix_spawnp (no shell), RAII UniqueFd pipes,
// non-blocking poll() with wall timeout, and bounded stdout/stderr capture.
//
//   const auto r = web::proc::run({"git", "status", "--short"}, {.cwd = "/repo"});
//   if (r.ok()) { ... r.out ... }

#include "c_api.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <fcntl.h>
#include <limits>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <string>
#include <string_view>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

extern char** environ;

namespace web::proc {

struct Options {
    std::string cwd{};
    std::string_view stdin_data{};
    std::chrono::milliseconds timeout = std::chrono::seconds(30);
    std::vector<std::string> extra_env{};
    size_t max_output_bytes = 64ULL * 1024 * 1024;
    size_t max_err_bytes = 1024ULL * 1024;
};

struct Result {
    int code = -1;
    std::string out;
    std::string err;
    bool timed_out = false;
    bool truncated = false;

    [[nodiscard]] auto ok() const noexcept -> bool {
        return code == 0 && !timed_out && !truncated;
    }
};

namespace detail {
inline void set_nonblock(int fd) noexcept {
    const int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags >= 0) {
        (void)::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    }
}

inline auto make_pipe(c_api::UniqueFd& read_end, c_api::UniqueFd& write_end) noexcept -> bool {
    std::array<int, 2> fds{-1, -1};
    if (::pipe(fds.data()) != 0) {
        return false;
    }
    // NOLINTBEGIN(cppcoreguidelines-pro-type-vararg)
    (void)::fcntl(fds[0], F_SETFD, FD_CLOEXEC);
    (void)::fcntl(fds[1], F_SETFD, FD_CLOEXEC);
    // NOLINTEND(cppcoreguidelines-pro-type-vararg)
    read_end.reset(fds[0]);
    write_end.reset(fds[1]);
    return true;
}
} // namespace detail

[[nodiscard]] inline auto run(const std::vector<std::string>& argv, const Options& opts = {}) -> Result {
    Result res;
    if (argv.empty()) {
        return res;
    }

    c_api::UniqueFd in_r;
    c_api::UniqueFd in_w;
    c_api::UniqueFd out_r;
    c_api::UniqueFd out_w;
    c_api::UniqueFd err_r;
    c_api::UniqueFd err_w;
    if (!detail::make_pipe(in_r, in_w) || !detail::make_pipe(out_r, out_w) || !detail::make_pipe(err_r, err_w)) {
        res.err = "pipe creation failed";
        return res;
    }

    posix_spawn_file_actions_t fa{};
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, in_r.get(), STDIN_FILENO);
    posix_spawn_file_actions_adddup2(&fa, out_w.get(), STDOUT_FILENO);
    posix_spawn_file_actions_adddup2(&fa, err_w.get(), STDERR_FILENO);
    posix_spawn_file_actions_addclose(&fa, in_r.get());
    posix_spawn_file_actions_addclose(&fa, in_w.get());
    posix_spawn_file_actions_addclose(&fa, out_r.get());
    posix_spawn_file_actions_addclose(&fa, out_w.get());
    posix_spawn_file_actions_addclose(&fa, err_r.get());
    posix_spawn_file_actions_addclose(&fa, err_w.get());
    if (!opts.cwd.empty()) {
#ifdef __APPLE__
        posix_spawn_file_actions_addchdir(&fa, opts.cwd.c_str());
#else
        posix_spawn_file_actions_addchdir_np(&fa, opts.cwd.c_str());
#endif
    }

    std::vector<char*> args;
    args.reserve(argv.size() + 1);
    for (const auto& a : argv) {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-const-cast): posix_spawnp takes char* const[]
        args.push_back(const_cast<char*>(a.c_str()));
    }
    args.push_back(nullptr);

    std::vector<std::string> env_store;
    std::vector<char*> env_ptrs;
    char** use_env = environ;
    if (!opts.extra_env.empty()) {
        auto key_of = [](std::string_view entry) noexcept -> std::string_view {
            const auto eq = entry.find('=');
            return eq == std::string_view::npos ? entry : entry.substr(0, eq);
        };
        if (environ != nullptr) {
            for (char** ep = environ; *ep != nullptr; ++ep) {
                const std::string_view ek = key_of(*ep);
                const bool overridden = std::ranges::any_of(
                    opts.extra_env, [&](const std::string& kv) -> bool { return key_of(kv) == ek; });
                if (!overridden) {
                    env_store.emplace_back(*ep);
                }
            }
        }
        for (const auto& kv : opts.extra_env) {
            env_store.push_back(kv);
        }
        env_ptrs.reserve(env_store.size() + 1);
        for (auto& s : env_store) {
            env_ptrs.push_back(s.data());
        }
        env_ptrs.push_back(nullptr);
        use_env = env_ptrs.data();
    }

    pid_t pid = 0;
    const int rc = ::posix_spawnp(&pid, args[0], &fa, nullptr, args.data(), use_env);
    posix_spawn_file_actions_destroy(&fa);
    in_r.reset();
    out_w.reset();
    err_w.reset();

    if (rc != 0) {
        res.err = "spawn failed: " + argv[0];
        return res;
    }

    detail::set_nonblock(in_w.get());
#ifdef F_SETNOSIGPIPE
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg)
    (void)::fcntl(in_w.get(), F_SETNOSIGPIPE, 1);
#endif
    detail::set_nonblock(out_r.get());
    detail::set_nonblock(err_r.get());

    size_t in_off = 0;
    if (opts.stdin_data.empty()) {
        in_w.reset();
    }

    const auto deadline = std::chrono::steady_clock::now() + opts.timeout;
    std::array<char, 16384> buf{};

    while (in_w.valid() || out_r.valid() || err_r.valid()) {
        const auto left =
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
        if (left.count() <= 0) {
            res.timed_out = true;
            (void)::kill(pid, SIGKILL);
            break;
        }

        std::array<pollfd, 3> pfds{};
        nfds_t nfds = 0;
        int idx_in = -1;
        int idx_out = -1;
        int idx_err = -1;
        if (in_w.valid()) {
            idx_in = static_cast<int>(nfds);
            pfds[nfds++] = {.fd = in_w.get(), .events = POLLOUT, .revents = 0};
        }
        if (out_r.valid()) {
            idx_out = static_cast<int>(nfds);
            pfds[nfds++] = {.fd = out_r.get(), .events = POLLIN, .revents = 0};
        }
        if (err_r.valid()) {
            idx_err = static_cast<int>(nfds);
            pfds[nfds++] = {.fd = err_r.get(), .events = POLLIN, .revents = 0};
        }

        const int poll_ms =
            static_cast<int>(std::min<long long>(left.count(), static_cast<long long>(std::numeric_limits<int>::max())));
        const int pr = ::poll(pfds.data(), nfds, poll_ms);
        if (pr < 0 && errno == EINTR) {
            continue;
        }
        if (pr <= 0) {
            continue;
        }

        if (idx_in >= 0) {
            const short rev = pfds[static_cast<size_t>(idx_in)].revents;
            if ((rev & (POLLERR | POLLHUP)) != 0) {
                in_w.reset();
            } else if ((rev & POLLOUT) != 0) {
                const ssize_t w = ::write(in_w.get(), opts.stdin_data.data() + in_off, opts.stdin_data.size() - in_off);
                if (w > 0) {
                    in_off += static_cast<size_t>(w);
                    if (in_off >= opts.stdin_data.size()) {
                        in_w.reset();
                    }
                } else if (!(w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR))) {
                    in_w.reset();
                }
            }
        }

        if (idx_out >= 0 && (pfds[static_cast<size_t>(idx_out)].revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
            const ssize_t r = ::read(out_r.get(), buf.data(), buf.size());
            if (r > 0) {
                const auto nr = static_cast<size_t>(r);
                if (opts.max_output_bytes > 0 && res.out.size() + nr > opts.max_output_bytes) {
                    res.truncated = true;
                    (void)::kill(pid, SIGKILL);
                    break;
                }
                res.out.append(buf.data(), nr);
            } else if (r == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
                out_r.reset();
            }
        }

        if (idx_err >= 0 && (pfds[static_cast<size_t>(idx_err)].revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
            const ssize_t r = ::read(err_r.get(), buf.data(), buf.size());
            if (r > 0) {
                if (res.err.size() < opts.max_err_bytes) {
                    const size_t keep = std::min(static_cast<size_t>(r), opts.max_err_bytes - res.err.size());
                    res.err.append(buf.data(), keep);
                }
            } else if (r == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
                err_r.reset();
            }
        }
    }

    in_w.reset();
    out_r.reset();
    err_r.reset();

    int status = 0;
    while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    if (!res.timed_out && !res.truncated && WIFEXITED(status)) {
        res.code = WEXITSTATUS(status);
    }
    return res;
}

} // namespace web::proc
