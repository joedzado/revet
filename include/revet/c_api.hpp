#pragma once
// Pointer views for C APIs (libsodium, zlib, sqlite, BSD sockets) that take unsigned char or sockaddr.
// The only place revet reinterprets pointers. char and unsigned char may alias any object, and
// sockaddr_in/sockaddr_in6 are the layouts the socket API expects behind a sockaddr*.

#include <concepts>
#include <netinet/in.h>
#include <span>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <unistd.h>

namespace web::c_api {

// NOLINTBEGIN(cppcoreguidelines-pro-type-reinterpret-cast,cppcoreguidelines-pro-type-const-cast)

inline auto uchars(std::string_view s) -> const unsigned char* {
    return reinterpret_cast<const unsigned char*>(s.data());
}

inline auto uchars(std::string& s) -> unsigned char* {
    return reinterpret_cast<unsigned char*>(s.data());
}

inline auto uchars(std::span<char> s) -> unsigned char* {
    return reinterpret_cast<unsigned char*>(s.data());
}

inline auto chars(std::span<const unsigned char> b) -> std::string_view {
    return {reinterpret_cast<const char*>(b.data()), b.size()};
}

inline auto chars(std::span<unsigned char> b) -> char* {
    return reinterpret_cast<char*>(b.data());
}

// NUL-terminated text from a C API that returns unsigned char (sqlite3_column_text); null stays null.
inline auto c_str(const unsigned char* p) -> const char* {
    return reinterpret_cast<const char*>(p);
}

// zlib's next_in is non-const unless ZLIB_CONST is defined; inflate and deflate never write through it.
inline auto zlib_input(std::string_view s) -> unsigned char* {
    return const_cast<unsigned char*>(uchars(s));
}

template<typename T>
concept SockAddrType = std::same_as<T, sockaddr> || std::same_as<T, sockaddr_in> || std::same_as<T, sockaddr_in6> ||
                       std::same_as<T, sockaddr_storage> || std::same_as<T, sockaddr_un>;

template<SockAddrType SockAddr>
inline auto sockaddr_of(SockAddr& addr) -> sockaddr* {
    return reinterpret_cast<sockaddr*>(&addr);
}

// POSIX writev() takes non-const iov_base even though it never mutates the buffer.
inline auto iov_of(std::string_view s) -> iovec {
    return {.iov_base = const_cast<char*>(s.data()), .iov_len = s.size()};
}

// NOLINTEND(cppcoreguidelines-pro-type-reinterpret-cast,cppcoreguidelines-pro-type-const-cast)

// Safe non-null pointer for C APIs (e.g. sqlite3_bind_text) where nullptr means SQL NULL.
inline auto non_null_cstr(std::string_view s) -> const char* {
    return s.empty() ? "" : s.data();
}

// Move-only RAII wrapper for POSIX file descriptors (sockets, pipes, files).
class UniqueFd {
public:
    explicit UniqueFd(int fd = -1) noexcept : fd_(fd) {}
    ~UniqueFd() {
        reset();
    }
    UniqueFd(const UniqueFd&) = delete;
    auto operator=(const UniqueFd&) -> UniqueFd& = delete;
    UniqueFd(UniqueFd&& other) noexcept : fd_(other.release()) {}
    auto operator=(UniqueFd&& other) noexcept -> UniqueFd& {
        if (this != &other) {
            reset(other.release());
        }
        return *this;
    }

    [[nodiscard]] auto get() const noexcept -> int { return fd_; }
    [[nodiscard]] auto valid() const noexcept -> bool { return fd_ >= 0; }
    explicit operator bool() const noexcept { return valid(); }

    [[nodiscard]] auto release() noexcept -> int {
        const int prev = fd_;
        fd_ = -1;
        return prev;
    }

    void reset(int fd = -1) noexcept {
        if (fd_ >= 0) {
            ::close(fd_);
        }
        fd_ = fd;
    }

private:
    int fd_ = -1;
};

} // namespace web::c_api
