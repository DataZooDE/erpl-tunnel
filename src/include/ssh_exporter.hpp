#pragma once

// SshExporter — `ssh -R` for tunnel_export: ask the bastion to listen on a port and
// forward every connection back to a service running here.
//
// Three things drive this design, all verified against libssh2 1.11.1 rather than
// assumed:
//
//  1. The session must be NON-BLOCKING once the accept loop starts. In blocking
//     mode libssh2_channel_forward_accept parks inside _libssh2_wait_socket with
//     the default infinite timeout, which is unusable under a mutex and makes
//     prompt shutdown impossible. Handshake, auth and forward_listen run blocking
//     (with a timeout) so failures surface in the pragma; everything after is
//     non-blocking and driven by polling the SSH socket.
//
//  2. ONE dedicated session per export. libssh2 sessions are not thread-safe, so an
//     export never reuses an import's session.
//
//  3. A keepalive is mandatory. An export is idle by definition until a peer
//     connects, so without one nobody notices a dead session until the moment it
//     is needed — and the sshd used in testing sets ClientAliveInterval 60.
//
// Locking: session_mu_ guards EVERY libssh2 call. It is never held across polling
// or across socket I/O to the local service, or a slow backend would stall the
// accept loop and every other connection sharing the session.

#include "tunnel_connection.hpp"
#include "tunnel_handle.hpp"

#include <libssh2.h>

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace duckdb {

class SshExporter : public TunnelHandle {
public:
    SshExporter(TunnelAuthParams auth, std::string local_host, int local_port,
                std::string remote_bind_host, int remote_port);
    ~SshExporter() override;

    // Connect, authenticate and ask the server to bind remote_port. Throws
    // actionably on failure. Returns once the listener is established.
    void Start(int timeout_seconds);

    void Close() override;
    TunnelConnectionAttributes GetAttributes() const override;
    bool IsActive() const override { return running_.load(); }

private:
    void AcceptLoop();
    void Pump(LIBSSH2_CHANNEL *channel);
    socket_t DialLocalService();
    void RecordError(const std::string &message);

    TunnelAuthParams auth_;

    LIBSSH2_SESSION *session_{nullptr};
    LIBSSH2_LISTENER *listener_{nullptr};
    socket_t ssh_socket_{kInvalidSocket};
    std::mutex session_mu_; // guards every libssh2 call

    mutable std::mutex mu_; // guards attrs_
    // remote_host is the address and remote_port the port on the server to listen on.
    // After Start() remote_port is the one it bound (0 asked it to choose).
    TunnelConnectionAttributes attrs_;
    std::atomic<bool> running_{false};
    std::thread accept_thread_;
    ConnectionWorkers workers_;
};

} // namespace duckdb
