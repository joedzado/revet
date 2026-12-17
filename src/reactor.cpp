#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <fcntl.h>
#include <simdjson.h>
#include <string_view>
#include <unistd.h>

#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__)
#include <sys/event.h>
#define REVET_HAS_KQUEUE 1
#elif defined(__linux__)
#include <sys/epoll.h>
#define REVET_HAS_EPOLL 1
#endif

namespace web::detail {

struct ReactorEvent {
    int fd = -1;
    bool is_listener = false;
    bool peer_closed_empty = false;
};

auto reactor_create() noexcept -> int {
#if defined(REVET_HAS_KQUEUE)
    const int fd = ::kqueue();
    if (fd >= 0) {
        (void)::fcntl(fd, F_SETFD, FD_CLOEXEC);
    }
    return fd;
#elif defined(REVET_HAS_EPOLL)
    return ::epoll_create1(EPOLL_CLOEXEC);
#else
    return -1;
#endif
}

// Listeners are one-shot too (EV_DISPATCH / EPOLLONESHOT): with several threads waiting on the
// queue, only one is woken per readiness and it drains accept() before re-arming.
auto reactor_add_listener(int ev_fd, int lfd) noexcept -> bool {
#if defined(REVET_HAS_KQUEUE)
    struct kevent ev {};
    EV_SET(&ev, static_cast<uintptr_t>(lfd), EVFILT_READ, EV_ADD | EV_ENABLE | EV_DISPATCH, 0, 0, nullptr);
    return ::kevent(ev_fd, &ev, 1, nullptr, 0, nullptr) == 0;
#elif defined(REVET_HAS_EPOLL)
    epoll_event ev{};
    ev.events = EPOLLIN | EPOLLONESHOT;
    ev.data.fd = lfd;
    return ::epoll_ctl(ev_fd, EPOLL_CTL_ADD, lfd, &ev) == 0;
#else
    (void)ev_fd;
    (void)lfd;
    return false;
#endif
}

auto reactor_rearm_listener(int ev_fd, int lfd) noexcept -> bool {
#ifdef REVET_HAS_KQUEUE
    struct kevent ev{};
    EV_SET(&ev, static_cast<uintptr_t>(lfd), EVFILT_READ, EV_ENABLE | EV_DISPATCH, 0, 0, nullptr);
    return ::kevent(ev_fd, &ev, 1, nullptr, 0, nullptr) == 0;
#elifdef REVET_HAS_EPOLL
    epoll_event ev{};
    ev.events = EPOLLIN | EPOLLONESHOT;
    ev.data.fd = lfd;
    return ::epoll_ctl(ev_fd, EPOLL_CTL_MOD, lfd, &ev) == 0;
#else
    (void)ev_fd;
    (void)lfd;
    return false;
#endif
}

auto reactor_arm_oneshot(int ev_fd, int fd) noexcept -> bool {
#if defined(REVET_HAS_KQUEUE)
    struct kevent ev {};
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast,performance-no-int-to-ptr)
    EV_SET(&ev, static_cast<uintptr_t>(fd), EVFILT_READ, EV_ADD | EV_ENABLE | EV_ONESHOT, 0, 0,
           reinterpret_cast<void*>(1));
    return ::kevent(ev_fd, &ev, 1, nullptr, 0, nullptr) == 0;
#elif defined(REVET_HAS_EPOLL)
    epoll_event ev{};
    ev.events = EPOLLIN | EPOLLONESHOT | EPOLLRDHUP;
    ev.data.fd = fd;
    return (::epoll_ctl(ev_fd, EPOLL_CTL_ADD, fd, &ev) == 0) ||
           (errno == EEXIST && ::epoll_ctl(ev_fd, EPOLL_CTL_MOD, fd, &ev) == 0);
#else
    (void)ev_fd;
    (void)fd;
    return false;
#endif
}

auto reactor_wait(int ev_fd, ReactorEvent* out, std::size_t max_events, int timeout_ms) noexcept -> int {
    const std::size_t cap = max_events > 64 ? 64 : max_events;
#if defined(REVET_HAS_KQUEUE)
    // Left uninitialized: kevent fills the first n, and only those are read.
    std::array<struct kevent, 64> events; // NOLINT(cppcoreguidelines-pro-type-member-init)
    const timespec ts{
        .tv_sec = timeout_ms / 1000,
        .tv_nsec = static_cast<long>(timeout_ms % 1000) * 1'000'000L,
    };
    const int n = ::kevent(ev_fd, nullptr, 0, events.data(), static_cast<int>(cap), &ts);
    if (n <= 0) {
        return n;
    }
    for (int i = 0; i < n; ++i) {
        // NOLINTBEGIN(cppcoreguidelines-pro-bounds-constant-array-index,cppcoreguidelines-pro-bounds-pointer-arithmetic)
        const auto& ev = events[static_cast<std::size_t>(i)];
        out[i] = ReactorEvent{
            .fd = static_cast<int>(ev.ident),
            .is_listener = (ev.udata == nullptr),
            .peer_closed_empty = ((ev.flags & EV_EOF) != 0 && ev.data == 0), // NOLINT(*-signed-bitwise)
        };
        // NOLINTEND(cppcoreguidelines-pro-bounds-constant-array-index,cppcoreguidelines-pro-bounds-pointer-arithmetic)
    }
    return n;
#elif defined(REVET_HAS_EPOLL)
    std::array<epoll_event, 64> events; // NOLINT(cppcoreguidelines-pro-type-member-init): epoll fills the first n
    const int n = ::epoll_wait(ev_fd, events.data(), static_cast<int>(cap), timeout_ms);
    if (n <= 0) {
        return n;
    }
    for (int i = 0; i < n; ++i) {
        // NOLINTBEGIN(cppcoreguidelines-pro-bounds-constant-array-index,cppcoreguidelines-pro-bounds-pointer-arithmetic)
        const auto& ev = events[static_cast<std::size_t>(i)];
        out[i] = ReactorEvent{
            .fd = ev.data.fd,
            .is_listener = false,
            .peer_closed_empty = ((ev.events & (EPOLLHUP | EPOLLERR | EPOLLRDHUP)) != 0 && (ev.events & EPOLLIN) == 0),
        };
        // NOLINTEND(cppcoreguidelines-pro-bounds-constant-array-index,cppcoreguidelines-pro-bounds-pointer-arithmetic)
    }
    return n;
#else
    (void)ev_fd;
    (void)out;
    (void)cap;
    (void)timeout_ms;
    return -1;
#endif
}

} // namespace web::detail

namespace web::ws::detail {

auto utf8_valid(std::string_view s) noexcept -> bool {
    return simdjson::validate_utf8(s);
}

} // namespace web::ws::detail
