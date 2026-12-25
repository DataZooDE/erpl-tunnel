// Standalone unit tests (Catch2) for the socket helpers shared by the SSH and mesh
// data planes (socket_compat.hpp). Real sockets on 127.0.0.1, no mocks. POSIX only:
// what they guard is descriptors beyond select()'s FD_SETSIZE and SIGPIPE.
// Built with -fsanitize=address by `make core_tests`, because an fd_set overflow
// does not have to crash by itself.
#define CATCH_CONFIG_MAIN
#include "catch.hpp"

#include "socket_compat.hpp"

#include <sys/resource.h>

#include <atomic>
#include <chrono>
#include <string>
#include <thread>
#include <vector>

using namespace duckdb;

namespace {

// Occupies the descriptors below FD_SETSIZE, so that every later one is beyond it.
struct ManyOpenFiles {
    std::vector<int> fds;
    ManyOpenFiles() {
        rlimit limit{};
        REQUIRE(getrlimit(RLIMIT_NOFILE, &limit) == 0);
        limit.rlim_cur = limit.rlim_max;
        REQUIRE(setrlimit(RLIMIT_NOFILE, &limit) == 0);
        do {
            fds.push_back(dup(0));
            REQUIRE(fds.back() >= 0);
        } while (fds.back() < FD_SETSIZE);
    }
    ~ManyOpenFiles() {
        for (int fd : fds) {
            close(fd);
        }
    }
};

struct SocketPair {
    int fd[2];
    SocketPair() { REQUIRE(socketpair(AF_UNIX, SOCK_STREAM, 0, fd) == 0); }
    ~SocketPair() {
        CloseSocketHandle(fd[0]);
        CloseSocketHandle(fd[1]);
    }
};

} // namespace

TEST_CASE("SendAll waits for a slow reader on a descriptor beyond FD_SETSIZE", "[socket]") {
    ManyOpenFiles many;
    SocketPair pair;
    SetSocketNonBlocking(pair.fd[0]);
    const std::string data(4 * 1024 * 1024, 'x'); // more than the socket buffers hold
    size_t received = 0;
    std::thread reader([&]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        char buf[16384];
        int n;
        while ((n = SocketRecv(pair.fd[1], buf, sizeof(buf))) > 0) {
            received += static_cast<size_t>(n);
        }
    });
    std::atomic<bool> running{true};
    const bool sent = SendAll(pair.fd[0], data.data(), data.size(), running);
    ShutdownWrite(pair.fd[0]);
    reader.join();
    CHECK(sent);
    CHECK(received == data.size());
}

TEST_CASE("SendAll to a peer that hung up fails instead of raising SIGPIPE", "[socket]") {
    SocketPair pair;
    CloseSocketHandle(pair.fd[1]);
    pair.fd[1] = kInvalidSocket;
    std::atomic<bool> running{true};
    CHECK_FALSE(SendAll(pair.fd[0], "data", 4, running));
}

TEST_CASE("SocketClosed sees that the peer hung up, also behind unread data", "[socket]") {
    std::string err;
    int port = 0;
    const socket_t listener = ListenTcp("127.0.0.1", port, err);
    const socket_t client = DialTcp("127.0.0.1", port, err, 2000);
    REQUIRE(WaitSocket(listener, POLLIN, 2000));
    const socket_t server = accept(listener, nullptr, nullptr);
    CHECK_FALSE(SocketClosed(client));
    REQUIRE(SocketSend(server, "data", 4) == 4);
    REQUIRE(WaitSocket(client, POLLIN, 2000));
    CHECK_FALSE(SocketClosed(client));
    CloseSocketHandle(server);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    CHECK(SocketClosed(client));
    CloseSocketHandle(client);
    CloseSocketHandle(listener);
}

TEST_CASE("DialTcp reaches a ListenTcp listener on descriptors beyond FD_SETSIZE", "[socket]") {
    ManyOpenFiles many;
    std::string err;
    int port = 0;
    const socket_t listener = ListenTcp("127.0.0.1", port, err);
    REQUIRE(SocketValid(listener));
    REQUIRE(port > 0);
    const socket_t client = DialTcp("127.0.0.1", port, err, 2000);
    CHECK(SocketValid(client));
    CHECK(WaitSocket(listener, POLLIN, 2000));
    CloseSocketHandle(client);

    int taken = port;
    CHECK_FALSE(SocketValid(ListenTcp("127.0.0.1", taken, err)));
    CHECK(err.find("local port " + std::to_string(port) + " is already in use") != std::string::npos);
    CloseSocketHandle(listener);

    CHECK_FALSE(SocketValid(DialTcp("127.0.0.1", port, err, 2000)));
    CHECK(err == "could not connect to 127.0.0.1:" + std::to_string(port));
}

TEST_CASE("ConnectionWorkers refuses a connection when no thread can be started", "[socket]") {
    ConnectionWorkers workers;
    std::atomic<int> served{0};
    REQUIRE(workers.Start([&]() { served++; }));
    rlimit limit{};
    REQUIRE(getrlimit(RLIMIT_NPROC, &limit) == 0);
    rlimit none = limit;
    none.rlim_cur = 0;
    REQUIRE(setrlimit(RLIMIT_NPROC, &none) == 0);
    const bool started = workers.Start([&]() { served++; });
    REQUIRE(setrlimit(RLIMIT_NPROC, &limit) == 0);
    if (geteuid() != 0) { // the limit does not apply to root
        CHECK_FALSE(started);
    }
    CHECK(workers.Start([&]() { served++; }));
    workers.JoinAll();
    CHECK(served == (started ? 3 : 2));
}
