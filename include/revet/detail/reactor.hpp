#pragma once

// The kqueue/epoll calls behind web::listen (src/reactor.cpp), declared once for both sides.

#include <cstddef>

namespace web::detail {

struct ReactorEvent {
    int fd = -1;
    bool peer_closed_empty = false;
};

auto reactor_create() noexcept -> int;
auto reactor_add_listener(int ev_fd, int lfd) noexcept -> bool;
auto reactor_rearm_listener(int ev_fd, int lfd) noexcept -> bool;
auto reactor_arm_oneshot(int ev_fd, int fd) noexcept -> bool;
auto reactor_wait(int ev_fd, ReactorEvent* out, std::size_t max_events, int timeout_ms) noexcept -> int;

} // namespace web::detail
