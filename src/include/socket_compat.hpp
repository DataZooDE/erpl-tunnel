#pragma once

// Cross-platform socket primitives shared by the SSH (tunnel_connection, ssh_exporter)
// and mesh (mesh_forwarder) data planes.
//
// Winsock diverges from BSD sockets in six ways that matter here, and every one of
// them is a silent bug rather than a compile error if you get it wrong:
//   1. SOCKET is an unsigned handle, so the classic `fd < 0` error test is ALWAYS
//      false on Windows — compare against kInvalidSocket instead.
//   2. setsockopt/getsockopt take char*, not void*.
//   3. socket I/O must use recv/send; read/write only work on CRT file descriptors.
//   4. closing a socket is closesocket(), not close().
//   5. non-blocking is ioctlsocket(FIONBIO), there is no fcntl.
//   6. errors come from WSAGetLastError() as WSAE* codes, not errno.
//
// Winsock also needs an explicit per-process startup, which EnsureSocketSubsystem
// handles.

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#include <cerrno>
#endif

#include <atomic>
#include <cstddef>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

namespace duckdb {

#ifdef _WIN32
using socket_t = SOCKET;
inline constexpr socket_t kInvalidSocket = INVALID_SOCKET; // (SOCKET)~0 — NOT -1
#else
using socket_t = int;
inline constexpr socket_t kInvalidSocket = -1;
#endif

inline bool SocketValid(socket_t s) {
    return s != kInvalidSocket;
}

inline int LastSocketError() {
#ifdef _WIN32
    return WSAGetLastError();
#else
    return errno;
#endif
}

// True when a non-blocking connect() reports "in progress / would block".
inline bool SocketConnectInProgress(int err) {
#ifdef _WIN32
    return err == WSAEWOULDBLOCK || err == WSAEINPROGRESS;
#else
    return err == EINPROGRESS || err == EWOULDBLOCK;
#endif
}

// True when a non-blocking accept()/recv() reports "nothing available right now".
inline bool SocketWouldBlock(int err) {
#ifdef _WIN32
    return err == WSAEWOULDBLOCK;
#else
    return err == EAGAIN || err == EWOULDBLOCK;
#endif
}

inline void CloseSocketHandle(socket_t s) noexcept {
    if (!SocketValid(s)) {
        return;
    }
#ifdef _WIN32
    closesocket(s);
#else
    close(s);
#endif
}

inline bool SetSocketNonBlocking(socket_t s) {
#ifdef _WIN32
    u_long on = 1;
    return ioctlsocket(s, FIONBIO, &on) == 0;
#else
    const int flags = fcntl(s, F_GETFL, 0);
    if (flags < 0) {
        return false;
    }
    return fcntl(s, F_SETFL, flags | O_NONBLOCK) == 0;
#endif
}

// The inverse of SetSocketNonBlocking. Needed because a timed connect() has to be
// non-blocking to be bounded, but the socket is handed to libssh2 afterwards, which
// manages blocking mode itself and expects to start from a blocking socket.
inline bool SetSocketBlocking(socket_t s) {
#ifdef _WIN32
    u_long off = 0;
    return ioctlsocket(s, FIONBIO, &off) == 0;
#else
    const int flags = fcntl(s, F_GETFL, 0);
    if (flags < 0) {
        return false;
    }
    return fcntl(s, F_SETFL, flags & ~O_NONBLOCK) == 0;
#endif
}

// Wraps the char*/void* optval divergence.
inline bool SetSocketOptInt(socket_t s, int level, int opt, int value) {
#ifdef _WIN32
    return setsockopt(s, level, opt, reinterpret_cast<const char *>(&value), sizeof(value)) == 0;
#else
    return setsockopt(s, level, opt, &value, sizeof(value)) == 0;
#endif
}

// recv/send rather than read/write, and an int length, so these are correct on both
// platforms. Return <0 on error, 0 on orderly shutdown by the peer.
inline int SocketRecv(socket_t s, char *buf, size_t len) {
    return static_cast<int>(recv(s, buf, static_cast<int>(len), 0));
}

inline int SocketSend(socket_t s, const char *buf, size_t len) {
#ifdef MSG_NOSIGNAL
    // A peer that hung up is an error of this connection. Without the flag it is a
    // SIGPIPE, which ends every process that does not ignore the signal.
    const int flags = MSG_NOSIGNAL;
#else
    const int flags = 0;
#endif
    return static_cast<int>(send(s, buf, static_cast<int>(len), flags));
}

// poll(), not select(): FD_SET with a descriptor >= FD_SETSIZE (1024) writes outside
// the fd_set, and a busy DuckDB process has such descriptors.
inline int PollSockets(pollfd *fds, unsigned count, int timeout_ms) {
#ifdef _WIN32
    return WSAPoll(fds, count, timeout_ms);
#else
    return poll(fds, count, timeout_ms);
#endif
}

// Wait until `s` is ready for `events` (POLLIN / POLLOUT) or has failed; the next call
// on the socket reports the failure. False on timeout.
inline bool WaitSocket(socket_t s, short events, int timeout_ms) {
    pollfd fd{};
    fd.fd = s;
    fd.events = events;
    return PollSockets(&fd, 1, timeout_ms) > 0;
}

// Write the whole buffer, tolerating short sends. A single send() may transfer
// fewer bytes than asked; treating that as fatal silently drops the remainder and
// corrupts the stream, which is exactly the bug this replaced in the mesh pump.
// Returns false if the socket failed or `running` went false mid-write.
inline bool SendAll(socket_t s, const char *buf, size_t len, const std::atomic<bool> &running) {
    size_t sent = 0;
    while (sent < len) {
        if (!running.load()) {
            return false;
        }
        const int n = SocketSend(s, buf + sent, len - sent);
        if (n > 0) {
            sent += static_cast<size_t>(n);
            continue;
        }
        if (n < 0 && SocketWouldBlock(LastSocketError())) {
            // WAIT for writability rather than retrying immediately. The socket may
            // be non-blocking (the mesh pump sets it so), and a peer that sends
            // faster than the local service reads would otherwise spin a whole core
            // here until the buffer drains. The bounded timeout keeps `running`
            // responsive so shutdown is not delayed by a stalled reader.
            WaitSocket(s, POLLOUT, 50);
            continue;
        }
        return false;
    }
    return true;
}

// Half-close the write side so the peer observes EOF. This is what carries the
// mesh bridge's CloseWrite through to the local client.
inline void ShutdownWrite(socket_t s) noexcept {
#ifdef _WIN32
    shutdown(s, SD_SEND);
#else
    shutdown(s, SHUT_WR);
#endif
}

// End the connection in both directions but keep the descriptor, so that a library that
// still uses it gets errors instead of another file.
inline void ShutdownSocket(socket_t s) noexcept {
#ifdef _WIN32
    shutdown(s, SD_BOTH);
#else
    shutdown(s, SHUT_RDWR);
#endif
}

// True when the peer closed the connection or it failed. recv() would tell only after all
// data before it has been read.
inline bool SocketClosed(socket_t s) {
    pollfd fd{};
    fd.fd = s;
    fd.events = POLLIN;
    short closed = POLLHUP | POLLERR | POLLNVAL;
#ifdef POLLRDHUP // Linux: the peer's side only, and on request
    fd.events |= POLLRDHUP;
    closed |= POLLRDHUP;
#endif
    return PollSockets(&fd, 1, 0) > 0 && (fd.revents & closed) != 0;
}

// Winsock requires an explicit per-process startup. Deliberately process-wide and
// deliberately never paired with WSACleanup: mesh tunnels and their Go runtime
// outlive any individual connection object, so a matched cleanup on some other
// object's destructor would pull the subsystem out from under them.
inline void EnsureSocketSubsystem() {
#ifdef _WIN32
    static std::once_flag once;
    std::call_once(once, []() {
        WSADATA wsa_data;
        WSAStartup(MAKEWORD(2, 2), &wsa_data);
    });
#endif
}

// Connect a TCP socket to host:port, resolving names and IPv6 via getaddrinfo.
// Returns kInvalidSocket and sets `err` on failure.
//
// The connect is NON-BLOCKING with an explicit deadline. A blocking connect()
// ignores our timeout entirely — the kernel's own retry schedule can hold a
// blackholed address for minutes — which would mean `tunnel_export(timeout => 5)`
// hanging far longer than asked, and a worker dialling a vanished local service
// stalling Close() while it waits.
inline socket_t DialTcp(const std::string &host, int port, std::string &err, int timeout_ms) {
    EnsureSocketSubsystem();
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo *res = nullptr;
    const std::string port_str = std::to_string(port);
    const int gai = getaddrinfo(host.c_str(), port_str.c_str(), &hints, &res);
    if (gai != 0 || res == nullptr) {
        err = "could not resolve '" + host + "': " + gai_strerror(gai);
        return kInvalidSocket;
    }
    socket_t sock = kInvalidSocket;
    bool timed_out = false;
    for (addrinfo *ai = res; ai != nullptr && !SocketValid(sock); ai = ai->ai_next) {
        socket_t s = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (!SocketValid(s)) {
            continue;
        }
        SetSocketNonBlocking(s);
        bool connected = connect(s, ai->ai_addr, static_cast<int>(ai->ai_addrlen)) == 0;
        if (!connected && SocketConnectInProgress(LastSocketError())) {
            if (WaitSocket(s, POLLOUT, timeout_ms)) {
                // Writable is not the same as connected: the error must be read back
                // with SO_ERROR or a refused connection looks like success.
                int soerr = 0;
                socklen_t len = sizeof(soerr);
                connected = getsockopt(s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char *>(&soerr), &len) == 0 &&
                            soerr == 0;
            } else {
                timed_out = true;
            }
        }
        if (connected) {
            SetSocketBlocking(s);
            sock = s;
        } else {
            CloseSocketHandle(s);
        }
    }
    freeaddrinfo(res);
    if (!SocketValid(sock)) {
        err = (timed_out ? "timed out connecting to " : "could not connect to ") + host + ":" + port_str;
    }
    return sock;
}

// Listen on bind_addr:port. Port 0 asks the OS for a free one; `port` receives the port
// that was bound. The listener is non-blocking, so an accept loop that waits with
// WaitSocket() never hangs in accept(). Returns kInvalidSocket and sets `err` on failure.
inline socket_t ListenTcp(const std::string &bind_addr, int &port, std::string &err) {
    EnsureSocketSubsystem();
    socket_t s = socket(AF_INET, SOCK_STREAM, 0);
    if (!SocketValid(s)) {
        err = "could not create a listening socket";
        return kInvalidSocket;
    }
#ifdef _WIN32
    // SO_REUSEADDR on Windows lets another local process hijack the port, which
    // would defeat the loopback-bind posture (FR-2/ADR-006). SO_EXCLUSIVEADDRUSE is
    // the Windows way to say "quick rebind, but exclusively mine".
    SetSocketOptInt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, 1);
#else
    SetSocketOptInt(s, SOL_SOCKET, SO_REUSEADDR, 1);
#endif
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<uint16_t>(port));
    addr.sin_addr.s_addr = inet_addr(bind_addr.c_str());
    socklen_t len = sizeof(addr);
    if (bind(s, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0) {
        err = "local port " + std::to_string(port) +
              " is already in use, or this user may not bind it. Choose a free local_port.";
    } else if (getsockname(s, reinterpret_cast<sockaddr *>(&addr), &len) != 0 || listen(s, SOMAXCONN) != 0) {
        err = "could not listen on local port " + std::to_string(port) + ".";
    } else {
        SetSocketNonBlocking(s);
        port = ntohs(addr.sin_port);
        return s;
    }
    CloseSocketHandle(s);
    return kInvalidSocket;
}

// The threads that serve a tunnel's connections, one each. Only the accept loop calls
// Start(), and Close() calls JoinAll() after it joined that loop, so there is no lock.
class ConnectionWorkers {
public:
    // Runs `serve` on a new thread, after joining those that have finished: a
    // long-lived tunnel would otherwise keep every thread it ever started. False if
    // the system cannot start one; the caller then drops the connection.
    bool Start(std::function<void()> serve) {
        for (auto it = workers_.begin(); it != workers_.end();) {
            if (it->done->load()) {
                it->thread.join();
                it = workers_.erase(it);
            } else {
                ++it;
            }
        }
        auto done = std::make_shared<std::atomic<bool>>(false);
        try {
            workers_.push_back(Worker{std::thread([serve, done]() {
                                          serve();
                                          done->store(true);
                                      }),
                                      done});
        } catch (const std::system_error &) {
            return false;
        }
        return true;
    }

    void JoinAll() {
        for (auto &worker : workers_) {
            worker.thread.join();
        }
        workers_.clear();
    }

private:
    struct Worker {
        std::thread thread;
        std::shared_ptr<std::atomic<bool>> done;
    };
    std::vector<Worker> workers_;
};

} // namespace duckdb
