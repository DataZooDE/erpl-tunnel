#include "ssh_exporter.hpp"

#include "duckdb/common/exception.hpp"

#include <chrono>
#include <utility>

namespace duckdb {

SshExporter::SshExporter(TunnelAuthParams auth, std::string local_host, int local_port,
                         std::string remote_bind_host, int remote_port)
    : auth_(std::move(auth)) {
    attrs_.direction = "export";
    attrs_.local_host = std::move(local_host);
    attrs_.local_port = local_port;
    // Without remote_host: the server's loopback only. It has to be said, because libssh2
    // turns "no host" into a request for all interfaces (0.0.0.0). And as an address: for
    // "localhost" sshd is content with ::1 when another service has the port on 127.0.0.1.
    attrs_.remote_host = remote_bind_host.empty() ? "127.0.0.1" : std::move(remote_bind_host);
    attrs_.remote_port = remote_port;
    attrs_.bind_addr = ""; // an export has no local listener
    attrs_.status = "Configuring";
}

SshExporter::~SshExporter() { Close(); }

void SshExporter::RecordError(const std::string &message) {
    std::lock_guard<std::mutex> lock(mu_);
    attrs_.error_message = message;
}

void SshExporter::Start(int timeout_seconds) {
    // Probe the local service FIRST. Failing here says "there is nothing to
    // export" before we involve the bastion at all, which is a far clearer error
    // than a listener that never receives anything useful.
    {
        std::string derr;
        socket_t probe = DialTcp(attrs_.local_host, attrs_.local_port, derr, TimeoutMs(timeout_seconds));
        if (!SocketValid(probe)) {
            throw IOException(
                "tunnel_export: nothing is listening on " + attrs_.local_host + ":" +
                std::to_string(attrs_.local_port) +
                ", so there is nothing to export. Start the local service first, or point "
                "local_host/local_port at it.");
        }
        CloseSocketHandle(probe);
    }

    OpenSshSession(auth_, timeout_seconds, "tunnel_export", session_, ssh_socket_, attrs_);

    int bound = 0;
    listener_ = libssh2_channel_forward_listen_ex(session_, attrs_.remote_host.c_str(), attrs_.remote_port,
                                                  &bound, SOMAXCONN);
    if (listener_ == nullptr) {
        // The server does not tell us WHICH of these it was, so name them all.
        throw IOException(
            "tunnel_export: the SSH server refused to bind remote port " +
            std::to_string(attrs_.remote_port) + " (" + SshErrorDetail(session_) + "). Common causes: " +
            "(1) sshd has 'AllowTcpForwarding no' or 'local' — it needs 'yes' or 'remote'; " +
            "(2) that port is already in use on " + auth_.ssh_host + "; " +
            "(3) ports below 1024 require root on the server. Choose a free port above 1024, "
            "or pass remote_port=0 to let the server pick one.");
    }
    if (bound == 0) {
        // Inbound channels are matched on (host, port); a listener stuck at port 0
        // can never match, so this would hang forever with no diagnostic.
        throw IOException(
            "tunnel_export: the SSH server accepted the forward but did not report the "
            "allocated port, so no connection could ever be routed to it. Pass an explicit "
            "remote_port instead of 0.");
    }

    // An export is idle until someone connects, so without a keepalive a dead
    // session is only discovered at the worst possible moment.
    libssh2_keepalive_config(session_, 1, 30);
    // Non-blocking from here — see the header for why this is load-bearing.
    libssh2_session_set_blocking(session_, 0);
    libssh2_session_set_timeout(session_, 0);

    attrs_.remote_port = bound;
    attrs_.status = "Exporting " + attrs_.local_host + ":" + std::to_string(attrs_.local_port) +
                    " on " + auth_.ssh_host + ":" + std::to_string(bound);
    running_.store(true);
    accept_thread_ = std::thread([this]() { AcceptLoop(); });
}

socket_t SshExporter::DialLocalService() {
    std::string err;
    const std::string &host = attrs_.local_host; // not changed since construction
    const int port = attrs_.local_port;
    // Short and fixed: this is a service on this machine, so a slow dial means it
    // is gone, not far away — and a long wait here delays Close().
    socket_t s = DialTcp(host, port, err, 5000);
    if (!SocketValid(s)) {
        // One dead backend must not kill the export — the service may be restarting.
        RecordError("tunnel_export: an inbound connection arrived but " + host + ":" +
                    std::to_string(port) +
                    " refused it. The exported service stopped or moved; restart it — the "
                    "export is still listening.");
    }
    return s;
}

void SshExporter::AcceptLoop() {
    while (running_.load()) {
        // Wait for the SSH socket OUTSIDE the session lock. The 100ms timeout also
        // makes this self-healing: a pump thread may consume the readable event
        // while a channel-open sits queued, and this wakeup picks it up anyway.
        WaitSocket(ssh_socket_, POLLIN, 100);
        if (!running_.load()) {
            break;
        }

        LIBSSH2_CHANNEL *chan = nullptr;
        int err = 0;
        {
            std::lock_guard<std::mutex> lock(session_mu_);
            chan = libssh2_channel_forward_accept(listener_);
            if (chan == nullptr) {
                err = libssh2_session_last_errno(session_);
            }
            int seconds_to_next = 0;
            libssh2_keepalive_send(session_, &seconds_to_next);
        }

        if (chan != nullptr) {
            if (!workers_.Start([this, chan]() { Pump(chan); })) {
                std::lock_guard<std::mutex> lock(session_mu_);
                libssh2_channel_free(chan);
            }
            continue;
        }
        // An empty queue shows up as EAGAIN or CHANNEL_UNKNOWN depending on the path
        // taken inside libssh2; neither is fatal. Only a dead transport is.
        if (err == LIBSSH2_ERROR_SOCKET_SEND || err == LIBSSH2_ERROR_SOCKET_RECV ||
            err == LIBSSH2_ERROR_SOCKET_DISCONNECT) {
            RecordError("tunnel_export: the SSH session to " + auth_.ssh_host +
                        " dropped; the export is no longer active. Re-run PRAGMA "
                        "tunnel_export. If this recurs while idle, raise sshd's "
                        "ClientAliveInterval.");
            running_.store(false);
            break;
        }
    }
}

void SshExporter::Pump(LIBSSH2_CHANNEL *channel) {
    socket_t local = DialLocalService();
    if (!SocketValid(local)) {
        std::lock_guard<std::mutex> lock(session_mu_);
        libssh2_channel_close(channel);
        libssh2_channel_free(channel);
        return;
    }
    SetSocketNonBlocking(local);

    char buf[16384];
    bool peer_eof = false; // the remote client is done sending, only the reply is left
    while (running_.load()) {
        bool idle = true;

        // local -> channel. Polling and recv() happen without the session lock.
        if (WaitSocket(local, POLLIN, 20)) {
            const int n = SocketRecv(local, buf, sizeof(buf));
            if (n == 0) {
                std::lock_guard<std::mutex> lock(session_mu_);
                libssh2_channel_send_eof(channel);
                break;
            }
            if (n < 0 && !SocketWouldBlock(LastSocketError())) {
                break;
            }
            if (n > 0) {
                idle = false;
                int off = 0;
                bool failed = false;
                while (off < n && running_.load()) {
                    ssize_t w;
                    {
                        std::lock_guard<std::mutex> lock(session_mu_);
                        w = libssh2_channel_write(channel, buf + off, static_cast<size_t>(n - off));
                    }
                    if (w == LIBSSH2_ERROR_EAGAIN) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(2));
                        continue;
                    }
                    if (w < 0) {
                        failed = true;
                        break;
                    }
                    off += static_cast<int>(w);
                }
                if (failed) {
                    break;
                }
            }
        }

        // channel -> local
        ssize_t m;
        int cerr = 0;
        bool eof = false;
        {
            std::lock_guard<std::mutex> lock(session_mu_);
            m = libssh2_channel_read(channel, buf, sizeof(buf));
            if (m < 0) {
                cerr = libssh2_session_last_errno(session_);
            } else if (m == 0) {
                eof = libssh2_channel_eof(channel) != 0;
            }
        }
        if (m > 0) {
            idle = false;
            if (!SendAll(local, buf, static_cast<size_t>(m), running_)) {
                break;
            }
        } else if (eof && !peer_eof) {
            ShutdownWrite(local);
            peer_eof = true;
        } else if (m < 0 && cerr != LIBSSH2_ERROR_EAGAIN) {
            break;
        }

        // Without this the pump spins on EAGAIN and starves the accept loop of the
        // session mutex, which silently overflows libssh2's listener queue.
        if (idle) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    }

    CloseSocketHandle(local);
    std::lock_guard<std::mutex> lock(session_mu_);
    libssh2_channel_close(channel);
    libssh2_channel_free(channel);
}

void SshExporter::Close() {
    running_.store(false);
    if (accept_thread_.joinable()) {
        accept_thread_.join();
    }
    workers_.JoinAll();

    // Every thread is joined, so nothing can touch the session any more. Order
    // matters: forward_cancel dereferences listener->session, so it must run before
    // the session is freed.
    if (listener_ != nullptr) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (libssh2_channel_forward_cancel(listener_) == LIBSSH2_ERROR_EAGAIN &&
               std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        listener_ = nullptr;
    }
    CloseSshSession(session_, ssh_socket_);

    std::lock_guard<std::mutex> lock(mu_);
    attrs_.status = kStatusClosed;
}

TunnelConnectionAttributes SshExporter::GetAttributes() const {
    std::lock_guard<std::mutex> lock(mu_);
    return attrs_;
}

} // namespace duckdb
