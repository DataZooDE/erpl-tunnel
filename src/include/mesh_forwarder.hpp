#pragma once

// MeshForwarder — the port-forward engine for a mesh backend. Binds a loopback
// (default) local TCP listener and, per accepted connection, dials host:port over
// the mesh (MeshBackend::Dial -> fd) and runs a bidirectional fd<->fd pump. Same
// lifecycle contract as the SSH path: loopback-by-default bind (FR-2), tracked
// workers joined on Close (FR-5). This is the mesh half of ADR-003's uniform
// Dial(host,port)->Stream engine; SSH streams are libssh2 channels, mesh streams
// are OS fds, but the accept/forward shape is the same.

#include "mesh_backend.hpp"
#include "socket_compat.hpp"
#include "tunnel_handle.hpp"
#include "tunnel_connection.hpp" // TunnelConnectionAttributes

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace duckdb {

class MeshForwarder : public TunnelHandle {
public:
    MeshForwarder(std::shared_ptr<MeshBackend> backend, std::string remote_host, int remote_port,
                  int local_port, bool bind_all);
    ~MeshForwarder();

    MeshForwarder(const MeshForwarder &) = delete;
    MeshForwarder &operator=(const MeshForwarder &) = delete;

    // Bring the backend up, bind the listener, start accepting. Throws actionably
    // (bad key / control unreachable / port in use). Waits up to timeout_seconds for
    // the listener to become connectable.
    void Start(int timeout_seconds);
    void Close() override;

    TunnelConnectionAttributes GetAttributes() const override;
    bool IsActive() const override { return running_.load(); }
    bool IsHealthy() const override;

private:
    void AcceptLoop();
    void Pump(socket_t client_sock, socket_t mesh_sock);

    std::shared_ptr<MeshBackend> backend_;
    TunnelConnectionAttributes attrs_;
    socket_t listen_sock_ = kInvalidSocket;
    std::atomic<bool> running_{false};
    std::thread accept_thread_;
    std::vector<std::thread> workers_;
    mutable std::mutex mu_;
};

} // namespace duckdb
