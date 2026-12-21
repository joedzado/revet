#pragma once

#include <cstdio>
#include <string_view>

namespace revet::detail {

// One line to stderr. Never throws, unlike std::println, which does when the write fails (a full disk, a
// log reader that has gone away); reporting an error must not become a second one.
inline void report(std::string_view what, std::string_view detail = {}) noexcept {
    ::flockfile(stderr); // the pieces stay one line when threads report together
    (void)std::fwrite(what.data(), 1, what.size(), stderr);
    if (!detail.empty()) {
        (void)std::fwrite(": ", 1, 2, stderr);
        (void)std::fwrite(detail.data(), 1, detail.size(), stderr);
    }
    (void)std::fputc('\n', stderr);
    ::funlockfile(stderr);
}

} // namespace revet::detail
