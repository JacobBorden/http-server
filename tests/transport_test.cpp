#include "http.h"
#include <gtest/gtest.h>

#include <arpa/inet.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <span>
#include <string>

#ifdef TEST_LOOPBACK_TRANSPORT
#include <tcp/loopback.h>
#else
#include "server.h"

// Observe the kernel-assigned port without reserving and releasing a second socket.
static int listenerFd = -1;
extern "C" int __real_listen(int, int);
extern "C" int __wrap_listen(int fd, int backlog) {
    const int result = __real_listen(fd, backlog);
    if (result == 0)
        listenerFd = fd;
    return result;
}
#endif

namespace {
struct Peer {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    Peer() = default;
    Peer(const Peer&) = delete;
    Peer& operator=(const Peer&) = delete;
    ~Peer() {
        if (fd >= 0)
            ::close(fd);
    }
};

#ifndef TEST_LOOPBACK_TRANSPORT
struct LegacyListener {
    Networking::Server server;
    explicit LegacyListener(int port) : server(port, Networking::IPv4) {}
    ~LegacyListener() {
        if (server.ServerIsRunning())
            server.Shutdown();
    }
};
#endif

TEST(Transport, BinaryPostAndSamePortRestart) {
    const std::string body("a\0\xff", 3);
    const std::string request = "POST / HTTP/1.1\r\nContent-Length: 3\r\n\r\n" + body;
    const std::string expected =
        "HTTP/1.1 200 OK\r\nContent-Type: text/html\r\nContent-Length: 3\r\n\r\n" + body;

    int port = 0;
    for (int pass = 0; pass < 2; ++pass) {
        SCOPED_TRACE(pass);
#ifdef TEST_LOOPBACK_TRANSPORT
        using namespace Networking::tcp;
        auto listener = Listener::listen(port);
        ASSERT_EQ(listener.status, Status::complete);
        const int boundPort = listener.owner.port();
#else
        listenerFd = -1;
        LegacyListener listener(port);
        auto& server = listener.server;
        ASSERT_GE(listenerFd, 0);
        sockaddr_in bound{};
        socklen_t size = sizeof(bound);
        ASSERT_EQ(::getsockname(listenerFd, reinterpret_cast<sockaddr*>(&bound), &size), 0);
        ASSERT_EQ(bound.sin_addr.s_addr, htonl(INADDR_LOOPBACK));
        const int boundPort = ntohs(bound.sin_port);
#endif
        ASSERT_GT(boundPort, 0);
        if (pass == 0)
            port = boundPort;
        ASSERT_EQ(boundPort, port);

        Peer peer;
        ASSERT_GE(peer.fd, 0);
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        address.sin_port = htons(port);
        ASSERT_EQ(::connect(peer.fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)), 0);
        ASSERT_EQ(::send(peer.fd, request.data(), request.size(), MSG_NOSIGNAL), request.size());
        // Peer closes its write side first so the server can immediately reuse the port.
        ASSERT_EQ(::shutdown(peer.fd, SHUT_WR), 0);

#ifdef TEST_LOOPBACK_TRANSPORT
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        auto client = listener.owner.accept(deadline);
        ASSERT_EQ(client.status, Status::complete);
        std::string received(request.size(), '\0');
        const auto read = client.owner.receive_exact(std::as_writable_bytes(std::span(received)), deadline);
        ASSERT_EQ(read.status, Status::complete);
        ASSERT_EQ(read.bytes, request.size());
#else
        auto client = server.Accept();
        const auto bytes = server.Receive(client);
        const std::string received(bytes.begin(), bytes.end());
#endif
        EXPECT_EQ(received, request);
        const auto response = HTTP::GenerateResponse(HTTP::ParseHttpRequest(received));
        EXPECT_EQ(response, expected);

#ifdef TEST_LOOPBACK_TRANSPORT
        const auto sent = client.owner.send_all(std::as_bytes(std::span(response)), deadline);
        EXPECT_EQ(sent.status, Status::complete);
        EXPECT_EQ(sent.bytes, expected.size());
        client.owner.close();
        listener.owner.close();
        EXPECT_FALSE(listener.owner.is_open());
        const auto& wire = expected;
#else
        // This pin sends with strlen. Characterize the exact short write, not binary success.
        const auto wire = expected.substr(0, expected.find('\0'));
        EXPECT_EQ(server.Send(response.c_str(), client), wire.size());
        server.DisconnectClient(client);
        server.Shutdown();
        EXPECT_FALSE(server.ServerIsRunning());
        const int result = ::fcntl(listenerFd, F_GETFD);
        const int error = errno;
        EXPECT_EQ(result, -1);
        EXPECT_EQ(error, EBADF);
#endif
        std::string actual;
        char buffer[128];
        for (;;) {
            const auto count = ::recv(peer.fd, buffer, sizeof(buffer), 0);
            ASSERT_GE(count, 0);
            if (count == 0)
                break;
            actual.append(buffer, count);
            ASSERT_LE(actual.size(), expected.size());
        }
        EXPECT_EQ(actual, wire);
    }
}
} // namespace
