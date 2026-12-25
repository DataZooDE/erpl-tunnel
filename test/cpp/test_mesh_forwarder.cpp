// Standalone unit tests (Catch2) for MeshForwarder's accept loop and byte pump: real
// sockets, with a stub MeshBackend whose Dial() returns one end of a socket pair, as
// the Go bridge does on Unix.
//
// Compile & run (needs DuckDB headers, Catch2, and libssh2 headers, e.g. from
// build/release/vcpkg_installed/<triplet>/include):
//   g++ -std=c++17 -O0 -g -fsanitize=address -ffunction-sections -fdata-sections -Wl,--gc-sections \
//       -DQUACK_TUNNEL_HAS_MESH \
//       -Iduckdb/src/include -Isrc/include -Iduckdb/third_party/catch \
//       test/cpp/test_mesh_forwarder.cpp src/mesh_forwarder.cpp \
//       -o build/test_mesh_forwarder
//   build/test_mesh_forwarder
#define CATCH_CONFIG_MAIN
#include "catch.hpp"

#include "mesh_forwarder.hpp"

#include <sys/resource.h>

#include <atomic>
#include <chrono>
#include <fstream>
#include <future>
#include <memory>
#include <string>
#include <thread>

namespace duckdb {

// The far end of the most recent Dial(), and the lowest descriptor Dial() may return.
static std::atomic<int> g_peer {-1};
static std::atomic<int> g_min_fd {0};

// Minimal definitions for the symbols src/mesh_forwarder.cpp references when linking
// without DuckDB and src/mesh_backend.cpp.
Exception::Exception(ExceptionType, const string &msg) : std::runtime_error(msg) {}
IOException::IOException(const string &msg) : Exception(ExceptionType::IO, msg) {}
ErrorData::ErrorData(const std::exception &ex) : initialized(true), type(ExceptionType::IO), raw_message(ex.what()) {}
MeshBackend::MeshBackend(MeshOptions opts) : opts_(std::move(opts)) {}
MeshBackend::~MeshBackend() = default;
void MeshBackend::EnsureUp() {}
long MeshBackend::Export(int, const std::string &, int) { return 0; }
void MeshBackend::Unexport(long) noexcept {}
std::string MeshBackend::SelfJson() { return "{}"; }
bool MeshBackend::IsOnline() { return true; }
MeshStream MeshBackend::Dial(const std::string &, int) {
    int fd[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, fd) != 0) {
        throw IOException("socketpair");
    }
    const int high = fcntl(fd[0], F_DUPFD, g_min_fd.load());
    close(fd[0]);
    g_peer.store(fd[1]);
    return high;
}

} // namespace duckdb

using namespace duckdb;

namespace {

struct Forwarder {
    MeshForwarder fwd;
    int port;

    Forwarder() : fwd(MakeBackend(), "peer", 9494, 0, false) {
        fwd.Start(5);
        port = fwd.GetAttributes().local_port;
        close(TakePeer()); // the far end of Start()'s own readiness probe
    }
    static std::shared_ptr<MeshBackend> MakeBackend() {
        MeshOptions opts;
        opts.kind = MeshKind::Tailscale;
        return std::make_shared<MeshBackend>(opts);
    }
    int Connect() const {
        const int s = socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(static_cast<uint16_t>(port));
        addr.sin_addr.s_addr = inet_addr("127.0.0.1");
        REQUIRE(connect(s, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == 0);
        return s;
    }
    static int TakePeer() {
        int fd = -1;
        for (int i = 0; i < 500 && (fd = g_peer.exchange(-1)) < 0; i++) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        REQUIRE(fd >= 0);
        return fd;
    }
};

std::string ReadToEnd(int s) {
    std::string out;
    char buf[4096];
    int n;
    while ((n = SocketRecv(s, buf, sizeof(buf))) > 0) {
        out.append(buf, static_cast<size_t>(n));
    }
    return out;
}

} // namespace

TEST_CASE("MeshForwarder pumps a connection on a descriptor beyond FD_SETSIZE", "[mesh_forwarder]") {
    rlimit limit{};
    REQUIRE(getrlimit(RLIMIT_NOFILE, &limit) == 0);
    limit.rlim_cur = limit.rlim_max;
    REQUIRE(setrlimit(RLIMIT_NOFILE, &limit) == 0);

    Forwarder f;
    g_min_fd.store(FD_SETSIZE + 100);
    const int client = f.Connect();
    const int peer = Forwarder::TakePeer();
    g_min_fd.store(0);
    REQUIRE(SocketSend(client, "ping", 4) == 4);
    char buf[4];
    REQUIRE(recv(peer, buf, 4, MSG_WAITALL) == 4);
    CHECK(std::string(buf, 4) == "ping");
    close(peer);
    CHECK(ReadToEnd(client).empty());
    close(client);
}

TEST_CASE("MeshForwarder delivers the reply to a client that is done sending", "[mesh_forwarder]") {
    Forwarder f;
    const int client = f.Connect();
    const int peer = Forwarder::TakePeer();
    REQUIRE(SocketSend(client, "request", 7) == 7);
    ShutdownWrite(client);
    CHECK(ReadToEnd(peer) == "request"); // returns only when the EOF arrives
    const std::string reply(200000, 'r');
    std::thread responder([&]() {
        std::atomic<bool> running{true};
        SendAll(peer, reply.data(), reply.size(), running);
        close(peer);
    });
    CHECK(ReadToEnd(client).size() == reply.size());
    responder.join();
    close(client);
}

TEST_CASE("MeshForwarder closes while a client has stopped reading", "[mesh_forwarder]") {
    Forwarder f;
    const int client = f.Connect();
    const int peer = Forwarder::TakePeer();
    SetSocketNonBlocking(peer);
    const std::string data(65536, 'x');
    while (WaitSocket(peer, POLLOUT, 300)) { // until every buffer on the way is full
        SocketSend(peer, data.data(), data.size());
    }
    auto closed = std::async(std::launch::async, [&]() { f.fwd.Close(); });
    CHECK(closed.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
    close(client);
    close(peer);
}

#ifdef __linux__
TEST_CASE("MeshForwarder joins finished connections while it runs", "[mesh_forwarder]") {
    // A finished thread keeps its stack (megabytes of address space) until it is joined.
    auto mapped_mb = []() {
        size_t pages = 0;
        std::ifstream("/proc/self/statm") >> pages;
        return pages * static_cast<size_t>(sysconf(_SC_PAGESIZE)) / (1024 * 1024);
    };
    Forwarder f;
    const size_t before = mapped_mb();
    for (int i = 0; i < 200; i++) {
        const int client = f.Connect();
        close(Forwarder::TakePeer());
        CHECK(ReadToEnd(client).empty());
        close(client);
    }
    CHECK(mapped_mb() < before + 200);
}
#endif
