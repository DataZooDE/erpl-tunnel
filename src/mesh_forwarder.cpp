#include "mesh_forwarder.hpp"

#include "duckdb/common/error_data.hpp"
#include "duckdb/common/exception.hpp"

#include <chrono>

namespace duckdb {

MeshForwarder::MeshForwarder(std::shared_ptr<MeshBackend> backend, std::string remote_host,
                             int remote_port, int local_port, bool bind_all)
    : backend_(std::move(backend)) {
    attrs_.backend = (backend_->Kind() == MeshKind::Tailscale) ? "tailscale"
                     : (backend_->Kind() == MeshKind::NetBird)  ? "netbird"
                                                                : "mesh";
    attrs_.remote_host = std::move(remote_host);
    attrs_.remote_port = remote_port;
    attrs_.local_port = local_port;
    attrs_.bind_addr = bind_all ? "0.0.0.0" : "127.0.0.1";
    attrs_.status = "Configuring";
}

MeshForwarder::~MeshForwarder() { Close(); }

void MeshForwarder::Start(int timeout_seconds) {
    // Bring the mesh node up first — surfaces auth/control errors before we bind.
    backend_->EnsureUp();

    std::string err;
    listen_sock_ = ListenTcp(attrs_.bind_addr, attrs_.local_port, err);
    if (!SocketValid(listen_sock_)) {
        throw IOException("Tunnel: " + err);
    }
    attrs_.status = "Listening on " + attrs_.bind_addr + ":" + std::to_string(attrs_.local_port);
    running_.store(true);
    accept_thread_ = std::thread([this]() { AcceptLoop(); });

    // Probe the listener, so that success means a client can connect (FR-6).
    const socket_t probe = DialTcp("127.0.0.1", attrs_.local_port, err, TimeoutMs(timeout_seconds));
    if (!SocketValid(probe)) {
        throw IOException("Tunnel: the local listener is not reachable: " + err +
                          ". Check that loopback connections aren't blocked.");
    }
    CloseSocketHandle(probe);
}

void MeshForwarder::AcceptLoop() {
    while (running_.load()) {
        if (!WaitSocket(listen_sock_, POLLIN, 100)) {
            continue;
        }
        socket_t client = accept(listen_sock_, nullptr, nullptr);
        if (!SocketValid(client)) {
            // The client is already gone, or the process is out of descriptors; the
            // pause keeps the second from spinning.
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            continue;
        }
        socket_t mesh_sock = kInvalidSocket;
        try {
            mesh_sock = static_cast<socket_t>(backend_->Dial(attrs_.remote_host, attrs_.remote_port));
        } catch (const std::exception &e) {
            std::lock_guard<std::mutex> lock(mu_);
            attrs_.error_message = ErrorData(e).RawMessage();
            CloseSocketHandle(client);
            continue;
        }
        if (!workers_.Start([this, client, mesh_sock]() { Pump(client, mesh_sock); })) {
            CloseSocketHandle(client);
            CloseSocketHandle(mesh_sock);
        }
        std::lock_guard<std::mutex> lock(mu_);
        attrs_.error_message.clear();
    }
}

void MeshForwarder::Pump(socket_t client_sock, socket_t mesh_sock) {
    // Bidirectional byte pump between the local client and the mesh stream. Both
    // are OS sockets, so recv/send (never read/write, which on Windows only work on
    // CRT file descriptors). Non-blocking, because a send() to a side that has stopped
    // reading would otherwise never return and Close() would wait for it for ever.
    SetSocketNonBlocking(client_sock);
    SetSocketNonBlocking(mesh_sock);
    char buf[16384];
    pollfd fds[2] = {};
    fds[0].fd = mesh_sock;
    fds[1].fd = client_sock;
    fds[0].events = fds[1].events = POLLIN;
    unsigned count = 2; // 1 = the client is done sending, only the reply is left
    while (running_.load()) {
        if (PollSockets(fds, count, 100) <= 0) {
            continue;
        }
        if (count == 2 && fds[1].revents != 0) {
            const int n = SocketRecv(client_sock, buf, sizeof(buf));
            if (n == 0) {
                // The local client is done sending; let the peer see EOF rather
                // than tearing the whole tunnel down mid-response.
                ShutdownWrite(mesh_sock);
                count = 1;
            } else if (n < 0 || !SendAll(mesh_sock, buf, static_cast<size_t>(n), running_)) {
                break;
            }
        }
        if (fds[0].revents != 0) {
            const int n = SocketRecv(mesh_sock, buf, sizeof(buf));
            if (n == 0) {
                ShutdownWrite(client_sock);
                break;
            }
            if (n < 0 || !SendAll(client_sock, buf, static_cast<size_t>(n), running_)) {
                break;
            }
        }
    }
    CloseSocketHandle(client_sock);
    CloseSocketHandle(mesh_sock);
}

void MeshForwarder::Close() {
    running_.store(false);
    if (accept_thread_.joinable()) {
        accept_thread_.join();
    }
    workers_.JoinAll();
    CloseSocketHandle(listen_sock_);
    listen_sock_ = kInvalidSocket;
    std::lock_guard<std::mutex> lock(mu_);
    attrs_.status = kStatusClosed;
}

TunnelConnectionAttributes MeshForwarder::GetAttributes() const {
    std::lock_guard<std::mutex> lock(mu_);
    return attrs_;
}

} // namespace duckdb
