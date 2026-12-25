#include "ssh_exporter.hpp"

#include "duckdb/common/exception.hpp"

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

    OpenSshSession(auth_, timeout_seconds, "tunnel_export", ssh_, attrs_);

    int bound = 0;
    listener_ = libssh2_channel_forward_listen_ex(ssh_.handle, attrs_.remote_host.c_str(), attrs_.remote_port, &bound,
                                                  SOMAXCONN);
    if (listener_ == nullptr) {
        // The server does not tell us WHICH of these it was, so name them all.
        throw IOException(
            "tunnel_export: the SSH server refused to bind remote port " + std::to_string(attrs_.remote_port) + " (" +
            SshErrorDetail(ssh_.handle) +
            "). Common causes: " + "(1) sshd has 'AllowTcpForwarding no' or 'local' — it needs 'yes' or 'remote'; " +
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

    attrs_.remote_port = bound;
    attrs_.status = "Exporting " + attrs_.local_host + ":" + std::to_string(attrs_.local_port) +
                    " on " + auth_.ssh_host + ":" + std::to_string(bound);
    StartForwarding(ssh_); // non-blocking from here, see the header
    accept_thread_ = std::thread([this]() { AcceptLoop(); });
}

void SshExporter::Serve(LIBSSH2_CHANNEL *channel) {
    std::string err;
    // Short and fixed: this is a service on this machine, so a slow dial means it
    // is gone, not far away — and a long wait here delays Close().
    const socket_t local = DialTcp(attrs_.local_host, attrs_.local_port, err, 5000);
    // One dead backend must not kill the export — the service may be restarting.
    RecordError(SocketValid(local) ? "" : err + ". Restart the exported service; the export still listens.");
    if (SocketValid(local)) {
        ForwardConnection(ssh_, channel, local);
    } else {
        CloseChannel(ssh_, channel);
    }
}

void SshExporter::AcceptLoop() {
    bool lost = false;
    while (ssh_.running.load() && !lost) {
        // Wait outside the session lock. The timeout matters: a forwarding thread may have
        // read the new connection from the socket already.
        WaitSocket(ssh_.socket, POLLIN, 100);
        LIBSSH2_CHANNEL *channel;
        {
            std::lock_guard<std::mutex> lock(ssh_.mutex);
            channel = libssh2_channel_forward_accept(listener_);
            // Without a new connection the error is EAGAIN. Whatever goes wrong with the
            // session instead, libssh2 reports as CHANNEL_UNKNOWN.
            lost = (channel == nullptr && libssh2_session_last_errno(ssh_.handle) != LIBSSH2_ERROR_EAGAIN) ||
                   !KeepSessionAlive(ssh_);
        }
        if (channel != nullptr && !workers_.Start([this, channel]() { Serve(channel); })) {
            CloseChannel(ssh_, channel);
        }
    }
    if (lost) {
        EndLostSession(ssh_, mu_, attrs_);
    }
}

void SshExporter::Close() {
    ssh_.running.store(false);
    if (accept_thread_.joinable()) {
        accept_thread_.join();
    }
    workers_.JoinAll();
    CloseSshSession(ssh_); // with the listener, here and on the server

    std::lock_guard<std::mutex> lock(mu_);
    attrs_.status = kStatusClosed;
}

TunnelConnectionAttributes SshExporter::GetAttributes() const {
    std::lock_guard<std::mutex> lock(mu_);
    return attrs_;
}

} // namespace duckdb
