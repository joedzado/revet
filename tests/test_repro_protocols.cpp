// Known WebSocket, mail, CSS and log bugs, one failing test each. See test_repro_server.cpp for [!shouldfail].
#include <algorithm>
#include <array>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <fcntl.h>
#include <filesystem>
#include <format>
#include <fstream>
#include <memory>
#include <revet/css.hpp>
#include <revet/html.hpp>
#include <revet/log.hpp>
#include <revet/mail.hpp>
#include <revet/websocket.hpp>
#include <sstream>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <sys/time.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {
const web::log::TuTag LOG(web::log::tags::ROUTES);

using Clock = std::chrono::steady_clock;
using std::chrono::milliseconds;

auto sockets() -> std::array<int, 2> {
    std::array<int, 2> fds{};
    REQUIRE(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds.data()) == 0);
    (void)std::signal(SIGPIPE, SIG_IGN);
    return fds;
}

void send_raw(int fd, std::string_view bytes) {
    REQUIRE(std::cmp_equal(::send(fd, bytes.data(), bytes.size(), 0), bytes.size()));
}

// A short client frame, masked with a zero key so the payload stays readable.
auto frame(unsigned char first, std::string_view payload) -> std::string {
    std::string out;
    out += static_cast<char>(first);
    out += static_cast<char>(0x80U | payload.size());
    out += std::string(4, '\0');
    out += payload;
    return out;
}
} // namespace

TEST_CASE("ws: silent peers that only announce large messages do not lock out others", "[repro][!shouldfail]") {
    constexpr std::size_t k_peers = web::ws::k_max_buffered / web::ws::k_max_message;
    std::vector<std::array<int, 2>> fds;
    std::vector<std::jthread> readers;
    for (std::size_t i = 0; i < k_peers; ++i) {
        fds.push_back(sockets());
        // Binary, 16 MiB announced, nothing sent.
        send_raw(fds.back()[1], std::string("\x82\xFF\0\0\0\0\x01\0\0\0\0\0\0\0", 14));
        readers.emplace_back([conn = web::ws::Conn::make(fds.back()[0])] -> void {
            try {
                (void)conn->recv();
            } catch (const std::exception&) { // NOLINT(bugprone-empty-catch): the peer going away ends the test
            }
        });
    }
    const auto give_up = Clock::now() + std::chrono::seconds(5);
    while (web::ws::detail::buffered_total() < web::ws::k_max_buffered && Clock::now() < give_up) {
        std::this_thread::sleep_for(milliseconds(5));
    }
    const auto victim = sockets();
    const auto conn = web::ws::Conn::make(victim[0]);
    send_raw(victim[1], frame(0x81, "hi"));
    std::string got;
    try {
        got = conn->recv().value_or(web::ws::Message{}).data;
    } catch (const std::exception& e) {
        got = e.what();
    }
    for (const auto& p : fds) {
        ::close(p[1]);
    }
    ::close(victim[1]);
    readers.clear();
    CHECK(got == "hi");
}

TEST_CASE("ws: a slow reader cannot stretch one send past the send timeout", "[repro][!shouldfail]") {
    const auto fds = sockets();
    const auto conn = web::ws::Conn::make(fds[0]);
    // Conn::make allows 5 s; 200 ms keeps the test short.
    const timeval tv{.tv_sec = 0, .tv_usec = 200'000};
    REQUIRE(::setsockopt(fds[0], SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv)) == 0);
    std::jthread reader([&](const std::stop_token& stop) -> void {
        std::vector<char> buf(8192);
        while (!stop.stop_requested()) {
            std::this_thread::sleep_for(milliseconds(50));
            (void)::recv(fds[1], buf.data(), buf.size(), MSG_DONTWAIT);
        }
    });
    const auto start = Clock::now();
    (void)conn->send_text(std::string(400'000, 'x'));
    const auto took = std::chrono::duration_cast<milliseconds>(Clock::now() - start);
    reader = {};
    ::close(fds[1]);
    CAPTURE(took.count());
    CHECK(took < milliseconds(1000)); // five times the timeout, with the write lock held throughout
}

TEST_CASE("ws: a compressed message may end with a final block", "[repro][!shouldfail]") {
    const auto fds = sockets();
    const auto conn = web::ws::Conn::make(fds[0]);
    conn->set_deflate(web::ws::negotiate_deflate("permessage-deflate"));
    // RFC 7692 §7.2.3.4, "A DEFLATE Block with BFINAL Set to 1".
    send_raw(fds[1], frame(0xC1, std::string_view("\xf3\x48\xcd\xc9\xc9\x07\x00\x00", 8)));
    std::string got;
    try {
        got = conn->recv().value_or(web::ws::Message{}).data;
    } catch (const std::exception& e) {
        got = e.what();
    }
    ::close(fds[1]);
    CHECK(got == "Hello");
}

TEST_CASE("mail: every encoded word in a subject fits in 75 characters", "[repro][!shouldfail]") {
    const auto mime = web::mail::build_mime(
        {.from = "app@example.com"},
        {.to = "ann@example.com", .subject = "Confirm your email address for Café Überblick", .text = "hello"});
    REQUIRE(mime.has_value());
    const auto at = mime->find("Subject: ") + 9;
    const auto word = mime->substr(at, mime->find_first_of(" \r", at) - at);
    CAPTURE(word, word.size());
    CHECK(word.starts_with("=?UTF-8?B?"));
    CHECK(word.size() <= 75); // RFC 2047 §2
}

TEST_CASE("css: classes that differ only in their hover rule stay apart", "[repro][!shouldfail]") {
    html::detail::style_registry().clear();
    const auto base = html::css_class{"color:red;"};
    const auto blue = base.pseudo_sel(":hover", "color:blue;");
    const auto green = base.pseudo_sel(":hover", "color:green;");
    (void)static_cast<html::Node>(blue);
    (void)static_cast<html::Node>(green);
    CHECK(html::detail::style_registry()[blue.name + ":hover"] == "color:blue;");
    CHECK(html::detail::style_registry()[green.name + ":hover"] == "color:green;");
    html::detail::style_registry().clear();
}

TEST_CASE("log: a file's tag marks its log lines on every thread", "[repro][!shouldfail]") {
    const auto path = std::filesystem::temp_directory_path() / std::format("revet_repro_log_{}", ::getpid());
    (void)std::fflush(stderr);
    const int saved = ::dup(STDERR_FILENO);
    const int file = ::open(path.c_str(), O_CREAT | O_TRUNC | O_WRONLY, 0600);
    ::dup2(file, STDERR_FILENO);
    std::jthread([] -> void { web::log::info("from a request thread"); }).join();
    (void)std::fflush(stderr);
    ::dup2(saved, STDERR_FILENO);
    ::close(saved);
    ::close(file);
    std::stringstream text;
    text << std::ifstream(path).rdbuf();
    std::filesystem::remove(path);
    CAPTURE(text.str());
    REQUIRE(text.str().contains("from a request thread"));
    CHECK(text.str().contains("[routes]")); // the tag this file declares
}
