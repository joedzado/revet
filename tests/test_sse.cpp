#include <array>
#include <catch2/catch_test_macros.hpp>
#include <revet/web.hpp>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

namespace {
auto make_socketpair() -> std::pair<int, int> {
    std::array<int, 2> fds{};
    REQUIRE(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds.data()) == 0);
    return {fds.at(0), fds.at(1)};
}

auto read_all(int fd, int timeout_ms = 200) -> std::string {
    std::string out;
    std::array<char, 4096> buf{};
    struct timeval tv {
        .tv_sec = 0, .tv_usec = timeout_ms * 1000
    };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    while (true) {
        const ssize_t n = ::recv(fd, buf.data(), buf.size(), 0);
        if (n <= 0) {
            break;
        }
        out.append(buf.data(), static_cast<size_t>(n));
    }
    return out;
}
} // namespace

TEST_CASE("SSEWriter::send emits correct event format") {
    auto [writer_fd, reader_fd] = make_socketpair();
    const web::SSEWriter sse{.fd = writer_fd};

    sse.send("hello world");
    ::shutdown(writer_fd, SHUT_WR);

    auto got = read_all(reader_fd);
    REQUIRE(got == "data: hello world\n\n");

    ::close(writer_fd);
    ::close(reader_fd);
}

TEST_CASE("SSEWriter::send includes event and id fields") {
    auto [writer_fd, reader_fd] = make_socketpair();
    const web::SSEWriter sse{.fd = writer_fd};

    sse.send("payload", "update", "42");
    ::shutdown(writer_fd, SHUT_WR);

    const auto got = read_all(reader_fd);
    REQUIRE(got.contains("id: 42\n"));
    REQUIRE(got.contains("event: update\n"));
    REQUIRE(got.contains("data: payload\n"));

    ::close(writer_fd);
    ::close(reader_fd);
}

TEST_CASE("SSEWriter::send splits multi-line data") {
    auto [writer_fd, reader_fd] = make_socketpair();
    const web::SSEWriter sse{.fd = writer_fd};

    sse.send("line1\nline2");
    ::shutdown(writer_fd, SHUT_WR);

    const auto got = read_all(reader_fd);
    REQUIRE(got.contains("data: line1\n"));
    REQUIRE(got.contains("data: line2\n"));

    ::close(writer_fd);
    ::close(reader_fd);
}

TEST_CASE("SSEWriter::send treats CRLF as one line ending") {
    auto [writer_fd, reader_fd] = make_socketpair();
    const web::SSEWriter sse{.fd = writer_fd};

    sse.send("a\r\nb");
    ::shutdown(writer_fd, SHUT_WR);

    REQUIRE(read_all(reader_fd) == "data: a\ndata: b\n\n");

    ::close(writer_fd);
    ::close(reader_fd);
}

TEST_CASE("SSEWriter::send treats a lone CR as a line ending") {
    auto [writer_fd, reader_fd] = make_socketpair();
    const web::SSEWriter sse{.fd = writer_fd};

    sse.send("a\rb");
    ::shutdown(writer_fd, SHUT_WR);

    REQUIRE(read_all(reader_fd) == "data: a\ndata: b\n\n");

    ::close(writer_fd);
    ::close(reader_fd);
}

TEST_CASE("SSEWriter::send keeps an empty line in the middle of data") {
    auto [writer_fd, reader_fd] = make_socketpair();
    const web::SSEWriter sse{.fd = writer_fd};

    sse.send("a\n\nb");
    ::shutdown(writer_fd, SHUT_WR);

    REQUIRE(read_all(reader_fd) == "data: a\ndata: \ndata: b\n\n");

    ::close(writer_fd);
    ::close(reader_fd);
}

TEST_CASE("SSEWriter::send adds no empty data line after a trailing line ending") {
    auto [writer_fd, reader_fd] = make_socketpair();
    const web::SSEWriter sse{.fd = writer_fd};

    sse.send("a\r\n");
    ::shutdown(writer_fd, SHUT_WR);

    REQUIRE(read_all(reader_fd) == "data: a\n\n");

    ::close(writer_fd);
    ::close(reader_fd);

    std::tie(writer_fd, reader_fd) = make_socketpair();
    const web::SSEWriter sse2{.fd = writer_fd};

    sse2.send("a\r");
    ::shutdown(writer_fd, SHUT_WR);

    REQUIRE(read_all(reader_fd) == "data: a\n\n");

    ::close(writer_fd);
    ::close(reader_fd);
}

TEST_CASE("SSEWriter::comment emits SSE comment") {
    auto [writer_fd, reader_fd] = make_socketpair();
    const web::SSEWriter sse{.fd = writer_fd};

    sse.comment("keepalive");
    ::shutdown(writer_fd, SHUT_WR);

    auto got = read_all(reader_fd);
    REQUIRE(got == ": keepalive\n\n");

    ::close(writer_fd);
    ::close(reader_fd);
}

TEST_CASE("SSEWriter::alive returns true on open socket") {
    auto [writer_fd, reader_fd] = make_socketpair();
    const web::SSEWriter sse{.fd = writer_fd};
    REQUIRE(sse.alive());
    ::close(writer_fd);
    ::close(reader_fd);
}

TEST_CASE("SSEWriter::alive stays true for a connected client that sent bytes") {
    auto [writer_fd, reader_fd] = make_socketpair();
    const web::SSEWriter sse{.fd = writer_fd};
    ::send(reader_fd, "stray", 5, 0);
    REQUIRE(sse.alive()); // the stray byte must be consumed, not peeked forever
    REQUIRE(sse.alive());
    ::close(writer_fd);
    ::close(reader_fd);
}

TEST_CASE("SSEWriter::alive returns false after peer closes") {
    auto [writer_fd, reader_fd] = make_socketpair();
    const web::SSEWriter sse{.fd = writer_fd};
    ::close(reader_fd);
    // Give OS time to propagate FIN
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    REQUIRE_FALSE(sse.alive());
    ::close(writer_fd);
}

TEST_CASE("Route with sse handler sends SSE headers and streams") {
    auto [server_fd, client_fd] = make_socketpair();

    std::vector<web::Route> routes;
    routes.push_back({
        .path = "/events",
        .sse = [](const web::Request&, web::SSEWriter& sse) -> void { sse.send("tick", "update"); },
    });

    // Simulate what listen() does for an SSE route
    web::Request req;
    req.method = web::Method::GET;
    req.path = web::Url("/events");

    auto it = std::ranges::find_if(
        routes, [&req](const web::Route& r) -> bool { return web::match_route(r.path, req.path.path, req.params); });

    REQUIRE(it != routes.end());
    REQUIRE(it->sse);

    const std::string_view sse_head = "HTTP/1.1 200 OK\r\n"
                                      "Content-Type: text/event-stream\r\n"
                                      "Cache-Control: no-cache\r\n"
                                      "Connection: keep-alive\r\n"
                                      "X-Accel-Buffering: no\r\n"
                                      "\r\n";
    ::send(server_fd, sse_head.data(), sse_head.size(), 0);
    web::SSEWriter writer{.fd = server_fd};
    it->sse(req, writer);
    ::shutdown(server_fd, SHUT_WR);

    const auto got = read_all(client_fd);
    REQUIRE(got.contains("Content-Type: text/event-stream"));
    REQUIRE(got.contains("event: update\n"));
    REQUIRE(got.contains("data: tick\n"));

    ::close(server_fd);
    ::close(client_fd);
}
