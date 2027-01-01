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
#include <poll.h>
#include <stop_token>
#include <system_error>
#include <utility>
#include <tcp/loopback.h>
#else
#include "server.h"
#endif

// Observe the kernel-assigned port without reserving and releasing a second socket.
static int listenerFd = -1;
extern "C" int __real_listen(int, int);
extern "C" int __wrap_listen(int fd, int backlog) {
    const int result = __real_listen(fd, backlog);
    if (result == 0)
        listenerFd = fd;
    return result;
}

#ifdef TEST_LOOPBACK_TRANSPORT
// Single-threaded fixture. A retry can reuse the failed socket's descriptor.
static int connectFd = -1;
static int connectCloses = 0;
extern "C" int __real_connect(int, const sockaddr*, socklen_t);
extern "C" int __wrap_connect(int fd, const sockaddr* address, socklen_t size) {
    connectFd = fd;
    connectCloses = 0;
    return __real_connect(fd, address, size);
}

// Let the peer reset a real, backpressured transfer without a timing race.
// Count local kernel acceptance independently of what the peer reads.
struct SendReset {
    int fd;
    Networking::tcp::Socket& receiver;
    Networking::tcp::Deadline deadline;
    std::size_t accepted = 0;
    std::string prefix = std::string(257, '?');
    Networking::tcp::Transfer read{};
    static inline SendReset* active = nullptr;
    ~SendReset() { active = nullptr; }
};

extern "C" ssize_t __real_send(int, const void*, size_t, int);
extern "C" ssize_t __wrap_send(int fd, const void* data, size_t size, int flags) {
    const auto count = __real_send(fd, data, size, flags);
    auto* reset = SendReset::active;
    if (reset && reset->fd == fd) {
        if (count > 0) {
            reset->accepted += static_cast<std::size_t>(count);
        } else if (count < 0 && errno == EAGAIN && reset->receiver.is_open()) {
            reset->read = reset->receiver.receive_exact(
                std::as_writable_bytes(std::span(reset->prefix)), reset->deadline);
            reset->receiver.close();
            errno = EAGAIN; // Preserve the actual send result across peer operations.
        }
    }
    return count;
}

// The serial fixture supplies the missing bytes after an idle poll, then
// requests stop only when the kernel reports those bytes readable.
struct CancelOnReadable {
    int fd;
    Networking::tcp::Socket& sender;
    std::span<const std::byte> suffix;
    Networking::tcp::Deadline deadline;
    std::stop_source stop;
    Networking::tcp::Transfer sent{};
    bool attempted = false;
    static inline CancelOnReadable* active = nullptr;
    ~CancelOnReadable() { active = nullptr; }
};

extern "C" int __real_ppoll(pollfd*, nfds_t, const timespec*, const sigset_t*);
extern "C" int __wrap_ppoll(pollfd* fds, nfds_t count, const timespec* timeout, const sigset_t* mask) {
    const int result = __real_ppoll(fds, count, timeout, mask);
    auto* probe = CancelOnReadable::active;
    if (probe && count == 1 && fds[0].fd == probe->fd && (fds[0].events & POLLIN)) {
        if (!probe->attempted && result == 0) {
            probe->attempted = true;
            probe->sent = probe->sender.send_all(probe->suffix, probe->deadline);
        } else if (probe->attempted && result > 0 && (fds[0].revents & POLLIN)) {
            probe->stop.request_stop();
        }
    }
    return result;
}

static int failedBindFd = -1;
static int failedBindCloses = 0;
extern "C" int __real_bind(int, const sockaddr*, socklen_t);
extern "C" int __wrap_bind(int fd, const sockaddr* address, socklen_t size) {
    const int result = __real_bind(fd, address, size);
    if (result < 0)
        failedBindFd = fd;
    return result;
}

static int acceptedFd = -1;
static int nextAcceptError = 0;
static int listenerCloses = 0;
static int acceptedCloses = 0;
extern "C" int __real_accept4(int, sockaddr*, socklen_t*, int);
extern "C" int __wrap_accept4(int fd, sockaddr* address, socklen_t* size, int flags) {
    // Fail before touching the kernel queue. Only the next attempt is affected.
    if (fd == listenerFd && nextAcceptError != 0) {
        errno = std::exchange(nextAcceptError, 0);
        return -1;
    }
    const int result = __real_accept4(fd, address, size, flags);
    if (fd == listenerFd && result >= 0)
        acceptedFd = result;
    return result;
}

extern "C" int __real_close(int);
extern "C" int __wrap_close(int fd) {
    if (fd >= 0 && fd == connectFd)
        ++connectCloses;
    if (fd >= 0 && fd == failedBindFd)
        ++failedBindCloses;
    if (fd >= 0 && fd == listenerFd)
        ++listenerCloses;
    if (fd >= 0 && fd == acceptedFd)
        ++acceptedCloses;
    return __real_close(fd);
}
#endif

namespace {
struct SocketFd {
    const int fd;
    explicit SocketFd(int socket = ::socket(AF_INET, SOCK_STREAM, 0)) : fd(socket) {}
    SocketFd(const SocketFd&) = delete;
    SocketFd& operator=(const SocketFd&) = delete;
    ~SocketFd() {
        if (fd >= 0)
            ::close(fd);
    }
};

void expectClosed(int fd) {
    const int result = ::fcntl(fd, F_GETFD);
    const int error = errno;
    EXPECT_EQ(result, -1);
    EXPECT_EQ(error, EBADF);
}

#ifdef TEST_LOOPBACK_TRANSPORT
void expectBusyPort(int port) {
    using namespace Networking::tcp;
    failedBindFd = -1;
    failedBindCloses = 0;
    {
        auto conflict = Listener::listen(port);
        EXPECT_EQ(conflict.status, Status::error);
        EXPECT_EQ(conflict.error, std::make_error_code(std::errc::address_in_use));
        EXPECT_FALSE(conflict.owner.is_open());
        EXPECT_EQ(conflict.owner.port(), 0);
        ASSERT_GE(failedBindFd, 0);
        EXPECT_NE(failedBindFd, listenerFd);
        EXPECT_EQ(failedBindCloses, 1);
        expectClosed(failedBindFd);
    }
    EXPECT_EQ(failedBindCloses, 1);
    // The peer can reuse this descriptor number as soon as it opens.
    failedBindFd = -1;
}

// Construct before both owners so the counts include their destructors.
struct CloseAudit {
    CloseAudit() {
        listenerFd = acceptedFd = connectFd = -1;
        listenerCloses = acceptedCloses = 0;
    }
    ~CloseAudit() {
        nextAcceptError = 0;
        if (connectFd >= 0)
            EXPECT_EQ(connectCloses, 1);
        if (listenerFd >= 0)
            EXPECT_EQ(listenerCloses, 1);
        if (acceptedFd >= 0)
            EXPECT_EQ(acceptedCloses, 1);
    }
};
#else
struct LegacyListener {
    Networking::Server server;
    explicit LegacyListener(int port) : server(port, Networking::IPv4) {}
    ~LegacyListener() {
        if (server.ServerIsRunning())
            server.Shutdown();
    }
};
#endif

enum class CloseFirst { peer, server };

void expectWireThroughEof(int fd, const std::string& expected) {
    std::string actual;
    char buffer[128];
    for (;;) {
        const auto count = ::recv(fd, buffer, sizeof(buffer), 0);
        ASSERT_GE(count, 0);
        if (count == 0)
            break;
        actual.append(buffer, count);
        ASSERT_LE(actual.size(), expected.size());
    }
    EXPECT_EQ(actual, expected);
}

void checkRestart(CloseFirst first) {
    const std::string body("a\0\xff", 3);
    const std::string request = "POST / HTTP/1.1\r\nContent-Length: 3\r\n\r\n" + body;
    const std::string expected =
        "HTTP/1.1 200 OK\r\nContent-Type: text/html\r\nContent-Length: 3\r\n\r\n" + body;

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    for (int pass = 0; pass < 2; ++pass) {
        SCOPED_TRACE(pass);
        const int port = ntohs(address.sin_port);
#ifdef TEST_LOOPBACK_TRANSPORT
        using namespace Networking::tcp;
        CloseAudit audit;
        auto listener = Listener::listen(port);
        ASSERT_EQ(listener.status, Status::complete) << listener.error.message();
        ASSERT_GE(listenerFd, 0);
        const int boundPort = listener.owner.port();
#else
        if (pass == 1 && first == CloseFirst::server) {
            // Probe the legacy bind directly. Its constructor retries and can exit on failure.
            SocketFd replacement;
            ASSERT_GE(replacement.fd, 0);
            const int result = ::bind(replacement.fd, reinterpret_cast<sockaddr*>(&address), sizeof(address));
            const int error = errno;
            ASSERT_EQ(result, -1);
            EXPECT_EQ(error, EADDRINUSE);
            return;
        }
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
        if (pass == 0) {
#ifdef TEST_LOOPBACK_TRANSPORT
            ASSERT_NO_FATAL_FAILURE(expectBusyPort(boundPort));
#endif
            address.sin_port = htons(boundPort);
        } else {
            ASSERT_EQ(boundPort, port);
        }

        SocketFd peer;
        ASSERT_GE(peer.fd, 0);
        ASSERT_EQ(::connect(peer.fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)), 0);
        ASSERT_EQ(::send(peer.fd, request.data(), request.size(), MSG_NOSIGNAL), request.size());
        // In the server-first case the peer stays writable until it observes EOF.
        if (first == CloseFirst::peer) {
            ASSERT_EQ(::shutdown(peer.fd, SHUT_WR), 0);
        }

#ifdef TEST_LOOPBACK_TRANSPORT
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        auto client = listener.owner.accept(deadline);
        ASSERT_EQ(client.status, Status::complete);
        ASSERT_GE(acceptedFd, 0);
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
        EXPECT_FALSE(client.owner.is_open());
        listener.owner.close();
        EXPECT_FALSE(listener.owner.is_open());
        expectClosed(acceptedFd);
        expectClosed(listenerFd);
        // Repeated close and subsequent destruction must leave both descriptors alone.
        client.owner.close();
        listener.owner.close();
        const auto& wire = expected;
#else
        // This pin sends with strlen. Characterize the exact short write, not binary success.
        const auto wire = expected.substr(0, expected.find('\0'));
        EXPECT_EQ(server.Send(response.c_str(), client), wire.size());
        server.DisconnectClient(client);
        expectClosed(client.clientSocket);
        server.Shutdown();
        EXPECT_FALSE(server.ServerIsRunning());
        expectClosed(listenerFd);
#endif
        ASSERT_NO_FATAL_FAILURE(expectWireThroughEof(peer.fd, wire));
    }
}

TEST(Transport, PeerFirstBinaryPostAndRestart) {
    checkRestart(CloseFirst::peer);
}

TEST(Transport, ServerFirstBinaryPostAndRestart) {
    checkRestart(CloseFirst::server);
}

#ifdef TEST_LOOPBACK_TRANSPORT
void connectPeer(const SocketFd& peer, int port) {
    ASSERT_GT(port, 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(port);
    ASSERT_GE(peer.fd, 0);
    ASSERT_EQ(::connect(peer.fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)), 0);
}

TEST(Transport, QueuedBinaryPostSurvivesAcceptFailureAndInterrupt) {
    using namespace Networking::tcp;
    CloseAudit audit;
    auto listener = Listener::listen(0);
    ASSERT_EQ(listener.status, Status::complete) << listener.error.message();
    ASSERT_GE(listenerFd, 0);
    const int port = listener.owner.port();
    SocketFd peer;
    ASSERT_NO_FATAL_FAILURE(connectPeer(peer, port));
    const std::string body("a\0\xff", 3);
    const std::string request = "POST / HTTP/1.1\r\nContent-Length: 3\r\n\r\n" + body;
    ASSERT_EQ(::send(peer.fd, request.data(), request.size(), MSG_NOSIGNAL), request.size());
    ASSERT_EQ(::shutdown(peer.fd, SHUT_WR), 0);

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    {
        nextAcceptError = EMFILE;
        auto failed = listener.owner.accept(deadline);
        ASSERT_EQ(nextAcceptError, 0);
        ASSERT_EQ(failed.status, Status::error);
        EXPECT_EQ(failed.error, std::make_error_code(std::errc::too_many_files_open));
        EXPECT_FALSE(failed.owner.is_open());
        EXPECT_EQ(acceptedFd, -1);
    }
    ASSERT_TRUE(listener.owner.is_open());
    ASSERT_EQ(listener.owner.port(), port);
    ASSERT_EQ(listenerCloses, 0);

    // The caller retries EMFILE. The library must handle EINTR within that retry.
    nextAcceptError = EINTR;
    auto client = listener.owner.accept(deadline);
    ASSERT_EQ(nextAcceptError, 0);
    ASSERT_EQ(client.status, Status::complete) << client.error.message();
    ASSERT_GE(acceptedFd, 0);
    std::string received(request.size(), '\0');
    const auto read = client.owner.receive_exact(std::as_writable_bytes(std::span(received)), deadline);
    ASSERT_EQ(read.status, Status::complete);
    ASSERT_EQ(read.bytes, request.size());
    ASSERT_EQ(received, request);

    const std::string expected =
        "HTTP/1.1 200 OK\r\nContent-Type: text/html\r\nContent-Length: 3\r\n\r\n" + body;
    const auto response = HTTP::GenerateResponse(HTTP::ParseHttpRequest(received));
    ASSERT_EQ(response, expected);
    const auto sent = client.owner.send_all(std::as_bytes(std::span(response)), deadline);
    ASSERT_EQ(sent.status, Status::complete);
    ASSERT_EQ(sent.bytes, expected.size());
    client.owner.close();
    expectWireThroughEof(peer.fd, expected);
}

TEST(Transport, RefusedConnectClosesOnceAndRetriesBinaryPost) {
    using namespace Networking::tcp;
    CloseAudit audit;
    // Keep the port reserved between the real refusal and the retry.
    SocketFd server;
    ASSERT_GE(server.fd, 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t size = sizeof(address);
    ASSERT_EQ(::bind(server.fd, reinterpret_cast<sockaddr*>(&address), size), 0);
    ASSERT_EQ(::getsockname(server.fd, reinterpret_cast<sockaddr*>(&address), &size), 0);
    const int port = ntohs(address.sin_port);
    ASSERT_GT(port, 0);

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    {
        auto refused = Socket::connect(port, deadline);
        ASSERT_EQ(refused.status, Status::error);
        EXPECT_EQ(refused.error, std::make_error_code(std::errc::connection_refused));
        EXPECT_FALSE(refused.owner.is_open());
        ASSERT_GE(connectFd, 0);
        EXPECT_EQ(connectCloses, 1);
        expectClosed(connectFd);
    }
    EXPECT_EQ(connectCloses, 1);

    ASSERT_EQ(::listen(server.fd, 1), 0);
    auto peer = Socket::connect(port, deadline);
    ASSERT_EQ(peer.status, Status::complete) << peer.error.message();
    SocketFd accepted(::accept4(server.fd, nullptr, nullptr, SOCK_CLOEXEC));
    ASSERT_GE(accepted.fd, 0);

    const std::string body("a\0\xff", 3);
    const std::string request = "POST / HTTP/1.1\r\nContent-Length: 3\r\n\r\n" + body;
    const auto sent = peer.owner.send_all(std::as_bytes(std::span(request)), deadline);
    ASSERT_EQ(sent.status, Status::complete);
    ASSERT_EQ(sent.bytes, request.size());
    std::string received(request.size(), '\0');
    ASSERT_EQ(::recv(accepted.fd, received.data(), received.size(), MSG_WAITALL), request.size());
    ASSERT_EQ(received, request);

    const auto response = HTTP::GenerateResponse(HTTP::ParseHttpRequest(received));
    const std::string expected =
        "HTTP/1.1 200 OK\r\nContent-Type: text/html\r\nContent-Length: 3\r\n\r\n" + body;
    ASSERT_EQ(::send(accepted.fd, response.data(), response.size(), MSG_NOSIGNAL), response.size());
    ASSERT_EQ(::shutdown(accepted.fd, SHUT_WR), 0);
    std::string wire(expected.size() + 1, '?');
    const auto read = peer.owner.receive_exact(std::as_writable_bytes(std::span(wire)), deadline);
    EXPECT_EQ(read.status, Status::eof);
    EXPECT_FALSE(read.error);
    EXPECT_EQ(read.bytes, expected.size());
    EXPECT_EQ(wire, expected + '?');
}

TEST(Transport, ResetPreservesPartialBinaryRequestAndResponseBodies) {
    using namespace Networking::tcp;
    for (bool request : {true, false}) {
        SCOPED_TRACE(request ? "POST" : "response");
        CloseAudit audit;
        auto listener = Listener::listen(0);
        ASSERT_EQ(listener.status, Status::complete) << listener.error.message();
        ASSERT_GE(listenerFd, 0);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        auto peer = Socket::connect(listener.owner.port(), deadline);
        ASSERT_EQ(peer.status, Status::complete) << peer.error.message();
        ASSERT_GE(connectFd, 0);
        auto client = listener.owner.accept(deadline);
        ASSERT_EQ(client.status, Status::complete) << client.error.message();
        ASSERT_GE(acceptedFd, 0);

        auto& sender = request ? peer.owner : client.owner;
        auto& receiver = request ? client.owner : peer.owner;
        const int senderFd = request ? connectFd : acceptedFd;
        const int receiverFd = request ? acceptedFd : connectFd;
        const linger reset{1, 0};
        ASSERT_EQ(::setsockopt(senderFd, SOL_SOCKET, SO_LINGER, &reset, sizeof(reset)), 0);

        const std::string header = request ? "POST / HTTP/1.1\r\nContent-Length: 4\r\n\r\n"
                                           : "HTTP/1.1 200 OK\r\nContent-Length: 4\r\n\r\n";
        const std::string prefix("a\0\xff", 3);
        const auto wire = header + prefix;
        const auto sent = sender.send_all(std::as_bytes(std::span(wire)), deadline);
        ASSERT_EQ(sent.status, Status::complete);
        ASSERT_EQ(sent.bytes, wire.size());

        // Consume only the header. The body prefix stays queued ahead of the reset.
        std::string received(header.size(), '\0');
        const auto head = receiver.receive_exact(std::as_writable_bytes(std::span(received)), deadline);
        ASSERT_EQ(head.status, Status::complete);
        ASSERT_EQ(received, header);
        sender.close();
        expectClosed(senderFd);

        std::string body(4, '?');
        const auto read = receiver.receive_exact(std::as_writable_bytes(std::span(body)), deadline);
        EXPECT_EQ(read.status, Status::error);
        EXPECT_EQ(read.error, std::make_error_code(std::errc::connection_reset));
        EXPECT_EQ(read.bytes, prefix.size());
        EXPECT_EQ(body, prefix + '?');
        ASSERT_TRUE(receiver.is_open());
        ASSERT_GE(::fcntl(receiverFd, F_GETFD), 0);
        const auto retry = receiver.send_all(std::as_bytes(std::span(prefix)), deadline);
        EXPECT_EQ(retry.status, Status::error);
        EXPECT_EQ(retry.error, std::make_error_code(std::errc::broken_pipe));
        EXPECT_EQ(retry.bytes, 0);
        EXPECT_TRUE(receiver.is_open());
    }
}

TEST(Transport, ResetDuringBinaryPostAndResponseCountsLocallyAcceptedBytes) {
    using namespace Networking::tcp;
    std::string body(1024 * 1024, 'x');
    body[0] = '\0';
    body[1] = '\xff';
    const auto post = "POST / HTTP/1.1\r\nContent-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
    const auto response = HTTP::GenerateResponse(HTTP::ParseHttpRequest(post));
    ASSERT_EQ(response, "HTTP/1.1 200 OK\r\nContent-Type: text/html\r\nContent-Length: 1048576\r\n\r\n" + body);

    for (bool request : {true, false}) {
        SCOPED_TRACE(request ? "POST" : "response");
        CloseAudit audit;
        auto listener = Listener::listen(0);
        ASSERT_EQ(listener.status, Status::complete) << listener.error.message();
        ASSERT_GE(listenerFd, 0);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        auto peer = Socket::connect(listener.owner.port(), deadline);
        ASSERT_EQ(peer.status, Status::complete) << peer.error.message();
        ASSERT_GE(connectFd, 0);
        auto client = listener.owner.accept(deadline);
        ASSERT_EQ(client.status, Status::complete) << client.error.message();
        ASSERT_GE(acceptedFd, 0);

        auto& sender = request ? peer.owner : client.owner;
        auto& receiver = request ? client.owner : peer.owner;
        const int senderFd = request ? connectFd : acceptedFd;
        const int receiverFd = request ? acceptedFd : connectFd;
        const int cap = 32 * 1024;
        ASSERT_EQ(::setsockopt(senderFd, SOL_SOCKET, SO_SNDBUF, &cap, sizeof(cap)), 0);
        ASSERT_EQ(::setsockopt(receiverFd, SOL_SOCKET, SO_RCVBUF, &cap, sizeof(cap)), 0);
        const linger reset{1, 0};
        ASSERT_EQ(::setsockopt(receiverFd, SOL_SOCKET, SO_LINGER, &reset, sizeof(reset)), 0);

        const auto& wire = request ? post : response;
        SendReset probe{senderFd, receiver, deadline};
        SendReset::active = &probe;
        const auto sent = sender.send_all(std::as_bytes(std::span(wire)), deadline);
        SendReset::active = nullptr;
        ASSERT_FALSE(receiver.is_open());
        expectClosed(receiverFd);
        ASSERT_EQ(probe.read.status, Status::complete);
        ASSERT_EQ(probe.read.bytes, probe.prefix.size());
        EXPECT_EQ(probe.prefix, wire.substr(0, probe.prefix.size()));
        EXPECT_GT(probe.accepted, probe.prefix.size());
        EXPECT_LT(probe.accepted, wire.size());
        EXPECT_EQ(sent.bytes, probe.accepted);
        EXPECT_EQ(sent.status, Status::error);
        EXPECT_EQ(sent.error, std::make_error_code(std::errc::connection_reset));
        ASSERT_TRUE(sender.is_open());
        ASSERT_GE(::fcntl(senderFd, F_GETFD), 0);
        const auto retry = sender.send_all(std::as_bytes(std::span(probe.prefix)), deadline);
        EXPECT_EQ(retry.status, Status::error);
        EXPECT_EQ(retry.error, std::make_error_code(std::errc::broken_pipe));
        EXPECT_EQ(retry.bytes, 0);
        EXPECT_TRUE(sender.is_open());
    }
}

TEST(Transport, HalfClosedBinaryPostStillReceivesCompleteEcho) {
    using namespace Networking::tcp;
    CloseAudit audit;
    auto listener = Listener::listen(0);
    ASSERT_EQ(listener.status, Status::complete) << listener.error.message();
    ASSERT_GE(listenerFd, 0);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    auto peer = Socket::connect(listener.owner.port(), deadline);
    ASSERT_EQ(peer.status, Status::complete) << peer.error.message();
    ASSERT_GE(connectFd, 0);
    auto server = listener.owner.accept(deadline);
    ASSERT_EQ(server.status, Status::complete) << server.error.message();
    ASSERT_GE(acceptedFd, 0);

    const auto transfer = [&](Socket& sender, int fd, Socket& receiver,
                              const std::string& wire, std::string& received) {
        SCOPED_TRACE(fd == connectFd ? "POST" : "response");
        const auto bytes = std::as_bytes(std::span(wire));
        const auto sent = sender.send_all(bytes, deadline);
        ASSERT_EQ(sent.status, Status::complete);
        ASSERT_EQ(sent.bytes, wire.size());
        ASSERT_EQ(::shutdown(fd, SHUT_WR), 0);

        // Ask for one extra byte so the same call observes both data and FIN.
        received.assign(wire.size() + 1, '?');
        auto buffer = std::as_writable_bytes(std::span(received));
        const auto read = receiver.receive_exact(buffer, deadline);
        ASSERT_EQ(read.status, Status::eof);
        EXPECT_FALSE(read.error);
        ASSERT_EQ(read.bytes, wire.size());
        ASSERT_EQ(received, wire + '?');
        const auto again = receiver.receive_some(buffer.last(1), deadline);
        EXPECT_EQ(again.status, Status::eof);
        EXPECT_FALSE(again.error);
        EXPECT_EQ(again.bytes, 0);
        EXPECT_EQ(received.back(), '?');
        received.resize(read.bytes);

        const auto retry = sender.send_all(bytes, deadline);
        EXPECT_EQ(retry.status, Status::error);
        EXPECT_EQ(retry.error, std::make_error_code(std::errc::broken_pipe));
        EXPECT_EQ(retry.bytes, 0);
        EXPECT_TRUE(sender.is_open());
        EXPECT_TRUE(receiver.is_open());
        EXPECT_GE(::fcntl(connectFd, F_GETFD), 0);
        EXPECT_GE(::fcntl(acceptedFd, F_GETFD), 0);
    };

    std::string body(1024, 'x');
    body.front() = '\0';
    body.back() = '\xff';
    const auto post = "POST / HTTP/1.1\r\nContent-Length: 1024\r\n\r\n" + body;
    std::string request;
    ASSERT_NO_FATAL_FAILURE(transfer(peer.owner, connectFd, server.owner, post, request));

    const auto response = HTTP::GenerateResponse(HTTP::ParseHttpRequest(request));
    ASSERT_EQ(response, "HTTP/1.1 200 OK\r\nContent-Type: text/html\r\nContent-Length: 1024\r\n\r\n" + body);
    std::string echo;
    ASSERT_NO_FATAL_FAILURE(transfer(server.owner, acceptedFd, peer.owner, response, echo));
}

TEST(Transport, CancelOnReadablePreservesBinaryPostAndEchoForRetry) {
    using namespace Networking::tcp;
    CloseAudit audit;
    auto listener = Listener::listen(0);
    ASSERT_EQ(listener.status, Status::complete);
    ASSERT_GE(listenerFd, 0);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    auto peer = Socket::connect(listener.owner.port(), deadline);
    ASSERT_EQ(peer.status, Status::complete);
    ASSERT_GE(connectFd, 0);
    auto server = listener.owner.accept(deadline);
    ASSERT_EQ(server.status, Status::complete);
    ASSERT_GE(acceptedFd, 0);

    const auto transfer = [&](Socket& sender, int senderFd, Socket& receiver, int receiverFd,
                              const std::string& wire, std::string& received) {
        SCOPED_TRACE(senderFd == connectFd ? "POST" : "response");
        const auto bytes = std::as_bytes(std::span(wire));
        const auto split = wire.size() - 3;
        const auto sent = sender.send_all(bytes.first(split), deadline);
        ASSERT_EQ(sent.status, Status::complete);
        ASSERT_EQ(sent.bytes, split);

        received.assign(wire.size(), '?');
        auto buffer = std::as_writable_bytes(std::span(received));
        {
            CancelOnReadable probe{receiverFd, sender, bytes.subspan(split), deadline};
            CancelOnReadable::active = &probe;
            const auto read = receiver.receive_exact(buffer, deadline, probe.stop.get_token());
            ASSERT_TRUE(probe.attempted);
            ASSERT_EQ(probe.sent.status, Status::complete);
            ASSERT_EQ(probe.sent.bytes, 3);
            ASSERT_TRUE(probe.stop.stop_requested());
            ASSERT_EQ(read.status, Status::cancelled);
            EXPECT_FALSE(read.error);
            ASSERT_EQ(read.bytes, split);
            ASSERT_EQ(received, wire.substr(0, split) + "???");
        }
        ASSERT_TRUE(receiver.is_open());
        ASSERT_GE(::fcntl(receiverFd, F_GETFD), 0);
        ASSERT_EQ(::shutdown(senderFd, SHUT_WR), 0);
        const auto retry = receiver.receive_exact(buffer.subspan(split), deadline);
        ASSERT_EQ(retry.status, Status::complete);
        EXPECT_FALSE(retry.error);
        ASSERT_EQ(retry.bytes, 3);
        ASSERT_EQ(received, wire);
        const auto end = receiver.receive_some(buffer, deadline);
        ASSERT_EQ(end.status, Status::eof);
        EXPECT_FALSE(end.error);
        EXPECT_EQ(end.bytes, 0);
        EXPECT_EQ(received, wire);
    };

    const std::string body("a\0\xff" "b\0\xfe", 6);
    const auto post = "POST / HTTP/1.1\r\nContent-Length: 6\r\n\r\n" + body;
    std::string request;
    ASSERT_NO_FATAL_FAILURE(transfer(peer.owner, connectFd, server.owner, acceptedFd, post, request));
    const auto response = HTTP::GenerateResponse(HTTP::ParseHttpRequest(request));
    ASSERT_EQ(response, "HTTP/1.1 200 OK\r\nContent-Type: text/html\r\nContent-Length: 6\r\n\r\n" + body);
    std::string echo;
    ASSERT_NO_FATAL_FAILURE(transfer(server.owner, acceptedFd, peer.owner, connectFd, response, echo));
}

TEST(Transport, IncompleteBinaryPostReportsEofAndReleasesOwners) {
    using namespace Networking::tcp;
    CloseAudit audit;
    SocketFd peer;
    {
        auto listener = Listener::listen(0);
        ASSERT_EQ(listener.status, Status::complete) << listener.error.message();
        ASSERT_GE(listenerFd, 0);
        ASSERT_NO_FATAL_FAILURE(connectPeer(peer, listener.owner.port()));
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        auto client = listener.owner.accept(deadline);
        ASSERT_EQ(client.status, Status::complete);
        ASSERT_GE(acceptedFd, 0);

        const std::string partial = "POST / HTTP/1.1\r\nContent-Length: 3\r\n\r\n" +
                                    std::string("a\0", 2);
        ASSERT_EQ(::send(peer.fd, partial.data(), partial.size(), MSG_NOSIGNAL), partial.size());
        ASSERT_EQ(::shutdown(peer.fd, SHUT_WR), 0);
        std::string received(partial.size() + 1, '?');
        const auto read = client.owner.receive_exact(std::as_writable_bytes(std::span(received)), deadline);
        EXPECT_EQ(read.status, Status::eof);
        EXPECT_FALSE(read.error);
        EXPECT_EQ(read.bytes, partial.size());
        EXPECT_EQ(received, partial + '?');
        EXPECT_TRUE(client.owner.is_open());
        EXPECT_TRUE(listener.owner.is_open());
        // Leave both owners to clean up the incomplete exchange without explicit close.
    }
    expectClosed(acceptedFd);
    expectClosed(listenerFd);
    expectWireThroughEof(peer.fd, "");
}

TEST(Transport, FragmentedPostPreservesAllBytesBeforeLegacyFolding) {
    using namespace Networking::tcp;
    CloseAudit audit;
    auto listener = Listener::listen(0);
    ASSERT_EQ(listener.status, Status::complete) << listener.error.message();
    ASSERT_GE(listenerFd, 0);
    SocketFd peer;
    ASSERT_NO_FATAL_FAILURE(connectPeer(peer, listener.owner.port()));
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    auto client = listener.owner.accept(deadline);
    ASSERT_EQ(client.status, Status::complete);
    ASSERT_GE(acceptedFd, 0);

    const std::string header = "POST / HTTP/1.1\r\nContent-Length: 256\r\n\r\n";
    std::string body;
    for (int byte = 0; byte < 256; ++byte)
        body.push_back(static_cast<char>(byte));
    const auto request = header + body;
    std::string received(request.size(), '\0');
    // Read each fragment before sending the next, splitting CRLF and stopping after NUL.
    std::size_t offset = 0;
    for (const auto end : {header.size() - 1, header.size() + 1, request.size()}) {
        SCOPED_TRACE(offset);
        const auto length = end - offset;
        ASSERT_EQ(::send(peer.fd, request.data() + offset, length, MSG_NOSIGNAL), length);
        auto fragment = std::span(received).subspan(offset, length);
        const auto read = client.owner.receive_exact(std::as_writable_bytes(fragment), deadline);
        ASSERT_EQ(read.status, Status::complete);
        ASSERT_EQ(read.bytes, length);
        offset = end;
    }
    ASSERT_EQ(::shutdown(peer.fd, SHUT_WR), 0);
    ASSERT_EQ(received, request);

    // The parser still folds lines. Only LF disappears from this ordered byte sequence.
    auto folded = body;
    folded.erase(0x0a, 1);
    const std::string expected =
        "HTTP/1.1 200 OK\r\nContent-Type: text/html\r\nContent-Length: 255\r\n\r\n" + folded;
    const auto response = HTTP::GenerateResponse(HTTP::ParseHttpRequest(received));
    ASSERT_EQ(response, expected);
    const auto sent = client.owner.send_all(std::as_bytes(std::span(response)), deadline);
    ASSERT_EQ(sent.status, Status::complete);
    ASSERT_EQ(sent.bytes, expected.size());
    client.owner.close();
    listener.owner.close();
    expectWireThroughEof(peer.fd, expected);
}
#endif
} // namespace
