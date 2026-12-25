#include "tunnel_connection.hpp"
#include "tunnel_secret.hpp"
#include "ssh_host_key.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/main/secret/secret_manager.hpp"

#include <cerrno>
#include <chrono>
#include <mutex>
#include <thread>

namespace duckdb {

// libssh2 is initialised once per process, never torn down.
//
// This used to be a per-object libssh2_init()/libssh2_exit() pair (plus
// WSAStartup/WSACleanup), which meant destroying ONE tunnel called libssh2_exit()
// and WSACleanup() out from under every other tunnel still running in the process.
// Both are refcounted by some implementations and not by others, so it ranged from
// harmless to a crash depending on the build. Neither is safe to pair per object
// when tunnels are independent and concurrent, and there is nothing to gain from
// unloading them before exit.
static void EnsureSshSubsystem() {
    static std::once_flag once;
    std::call_once(once, []() {
        EnsureSocketSubsystem(); // process-wide WSAStartup on Windows, no-op elsewhere
        if (libssh2_init(0) != 0) {
            throw IOException("Failed to initialize the libssh2 library.");
        }
    });
}

std::string SshErrorDetail(LIBSSH2_SESSION *session) {
    char *message = nullptr;
    libssh2_session_last_error(session, &message, nullptr, 0);
    return message != nullptr ? message : "unknown error";
}

void OpenSshSession(const TunnelAuthParams &auth, int32_t timeout_seconds, const std::string &label, SshSession &ssh,
                    TunnelConnectionAttributes &attrs) {
    if (auth.ssh_host.empty()) {
        throw InvalidInputException(
            "SSH host is empty. Set it on the secret, e.g. "
            "CREATE SECRET s (TYPE ssh_tunnel, host 'bastion.example.com', user 'jump', password '…');");
    }
    if (auth.ssh_port < kMinPortNumber || auth.ssh_port > kMaxPortNumber) {
        throw InvalidInputException("SSH port must be between " + std::to_string(kMinPortNumber) + 
                                   " and " + std::to_string(kMaxPortNumber));
    }
    if (auth.ssh_user.empty()) {
        throw InvalidInputException("SSH user cannot be empty");
    }
    // Choose the credential before opening a socket, and use exactly the one that
    // auth_method names: never fall back from one to the other (FR-8).
    if (auth.auth_method == kAuthMethodAgent) {
        throw InvalidInputException(
            "Tunnel: SSH agent authentication is not supported. Use auth_method 'key' or "
            "'password' instead (set private_key_path/passphrase, or password, on the secret).");
    }
    const bool use_key = auth.auth_method == kAuthMethodKey && !auth.private_key_path.empty();
    const bool use_password = auth.auth_method == kAuthMethodPassword && !auth.password.empty();
    if (!use_key && !use_password) {
        throw InvalidInputException(
            label + ": the tunnel secret has no credentials for auth_method '" + auth.auth_method +
            "'. Use auth_method 'password' with password, or auth_method 'key' with private_key_path.");
    }

    EnsureSshSubsystem();
    attrs.ssh_host = auth.ssh_host;
    attrs.ssh_port = auth.ssh_port;
    attrs.ssh_user = auth.ssh_user;
    const std::string where = auth.ssh_host + ":" + std::to_string(auth.ssh_port);
    const int timeout_ms = TimeoutMs(timeout_seconds);

    std::string err;
    ssh.socket = DialTcp(auth.ssh_host, auth.ssh_port, err, timeout_ms);
    if (!SocketValid(ssh.socket)) {
        throw IOException(label + ": " + err + ". Check the host name and that the SSH server is "
                          "running and reachable.");
    }
    LIBSSH2_SESSION *session = ssh.handle = libssh2_session_init();
    if (session == nullptr) {
        throw IOException(label + ": could not initialise an SSH session.");
    }
    // Blocking with a bound timeout through handshake and login, so a hung server fails
    // inside the pragma.
    libssh2_session_set_timeout(session, timeout_ms);
    if (libssh2_session_handshake(session, ssh.socket) != 0) {
        throw IOException(label + ": SSH handshake with " + where + " failed (" + SshErrorDetail(session) +
                          "). Check that an SSH server listens there.");
    }

    // Verify the server's host key BEFORE authenticating (issue #16), so a mismatch
    // never sends the password or offers the key.
    attrs.host_key_type = HostKeyTypeLabel(session);
    attrs.host_key_fingerprint =
        VerifyHostKey(session, auth.host_key_fingerprint, auth.ssh_host, auth.ssh_port, label);
    attrs.host_key_verified = !auth.host_key_fingerprint.empty();

    const auto user_len = static_cast<unsigned int>(auth.ssh_user.length());
    const int rc = use_key ? libssh2_userauth_publickey_fromfile_ex(
                                 session, auth.ssh_user.c_str(), user_len, nullptr, auth.private_key_path.c_str(),
                                 auth.passphrase.empty() ? nullptr : auth.passphrase.c_str())
                           : libssh2_userauth_password_ex(
                                 session, auth.ssh_user.c_str(), user_len, auth.password.c_str(),
                                 static_cast<unsigned int>(auth.password.length()), nullptr);
    if (rc != 0) {
        throw IOException(label + ": SSH authentication failed for user '" + auth.ssh_user + "' on " + where +
                          " with auth_method '" + auth.auth_method + "' (" + SshErrorDetail(session) + ").");
    }
}

// Send what is left. False if the connection is broken.
static bool FlushUnsent(SshSession &ssh) {
    if (!ssh.unsent.empty()) {
        const int n = SocketSend(ssh.socket, ssh.unsent.data(), ssh.unsent.size());
        if (n < 0) {
            return SocketWouldBlock(LastSocketError());
        }
        ssh.unsent.erase(0, static_cast<size_t>(n));
    }
    return true;
}

// The send function of libssh2 while connections are forwarded. It always takes the whole
// packet. If it took a part, libssh2 would keep the rest, and send nothing else on the
// session until the very call that made the packet is repeated. With many threads on one
// session that ends in a deadlock: the caller waits for something else or is done, or the
// server has started a key exchange, which even the right call has to finish first.
static LIBSSH2_SEND_FUNC(SendOrKeep) {
    auto &ssh = *static_cast<SshSession *>(*abstract);
    ssh.unsent.append(static_cast<const char *>(buffer), length);
    return FlushUnsent(ssh) ? static_cast<ssize_t>(length) : -EPIPE;
}

void StartForwarding(SshSession &ssh) {
    *libssh2_session_abstract(ssh.handle) = &ssh;
    libssh2_session_callback_set2(ssh.handle, LIBSSH2_CALLBACK_SEND,
                                  reinterpret_cast<libssh2_cb_generic *>(SendOrKeep));
    libssh2_session_set_blocking(ssh.handle, 0);
    // Without a reply: libssh2 would store each one until the session ends.
    libssh2_keepalive_config(ssh.handle, 0, 30);
    ssh.running.store(true);
}

bool KeepSessionAlive(SshSession &ssh) {
    return FlushUnsent(ssh) && !SocketClosed(ssh.socket) && libssh2_keepalive_send(ssh.handle, nullptr) == 0;
}

void EndLostSession(SshSession &ssh, std::mutex &attrs_mutex, TunnelConnectionAttributes &attrs) {
    ssh.running.store(false);
    std::lock_guard<std::mutex> lock(attrs_mutex);
    attrs.status = std::string(kStatusClosed) + ": the SSH connection to " + attrs.ssh_host +
                   " was lost. Close this tunnel and open a new one.";
    attrs.error_message.clear();
}

void CloseSshSession(SshSession &ssh) {
    if (ssh.handle != nullptr) {
        // Say goodbye if the socket takes it, then cut the line. Sending and receiving fail
        // from here on, so that freeing the channels does not wait for the server.
        libssh2_session_set_blocking(ssh.handle, 0);
        libssh2_session_disconnect(ssh.handle, "Shutdown");
        ShutdownSocket(ssh.socket);
        libssh2_session_free(ssh.handle);
        ssh.handle = nullptr;
    }
    CloseSocketHandle(ssh.socket);
    ssh.socket = kInvalidSocket;
}

void CloseChannel(SshSession &ssh, LIBSSH2_CHANNEL *channel) {
    while (ssh.running.load()) {
        {
            std::lock_guard<std::mutex> lock(ssh.mutex);
            FlushUnsent(ssh);
            if (libssh2_channel_free(channel) != LIBSSH2_ERROR_EAGAIN) {
                return;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
}

void ForwardConnection(SshSession &ssh, LIBSSH2_CHANNEL *channel, socket_t sock) {
    SetSocketNonBlocking(sock);
    char buffer[16384];
    std::string to_channel, to_socket; // received from one side, not yet taken by the other
    bool sock_eof = false;             // the socket's peer is done sending
    bool eof_sent = false;             // ... and the server knows
    while (ssh.running.load()) {
        bool idle = true;

        if (to_channel.empty() && !sock_eof) {
            const int n = SocketRecv(sock, buffer, sizeof(buffer));
            if (n > 0) {
                to_channel.assign(buffer, static_cast<size_t>(n));
            } else if (n == 0) {
                sock_eof = true;
            } else if (!SocketWouldBlock(LastSocketError())) {
                break;
            }
        }

        {
            std::lock_guard<std::mutex> lock(ssh.mutex);
            FlushUnsent(ssh);
            // Only when the socket took everything before: that is the flow control.
            if (!to_channel.empty() && ssh.unsent.empty()) {
                const ssize_t n = libssh2_channel_write(channel, to_channel.data(), to_channel.size());
                if (n > 0) {
                    to_channel.erase(0, static_cast<size_t>(n));
                    idle = false;
                } else if (n < 0 && n != LIBSSH2_ERROR_EAGAIN) {
                    break;
                }
            }
            if (sock_eof && !eof_sent && to_channel.empty()) {
                eof_sent = libssh2_channel_send_eof(channel) == 0;
            }
            if (to_socket.empty()) {
                const ssize_t n = libssh2_channel_read(channel, buffer, sizeof(buffer));
                if (n > 0) {
                    to_socket.assign(buffer, static_cast<size_t>(n));
                } else if (n == 0) {
                    // The far side is done sending. All is done if this side is too, or if
                    // the server closed the channel: then nobody takes more data.
                    if (eof_sent || libssh2_channel_wait_closed(channel) == 0) {
                        break;
                    }
                    ShutdownWrite(sock);
                } else if (n != LIBSSH2_ERROR_EAGAIN) {
                    break;
                }
            }
        }

        if (!to_socket.empty()) {
            const int n = SocketSend(sock, to_socket.data(), to_socket.size());
            if (n > 0) {
                to_socket.erase(0, static_cast<size_t>(n));
                idle = false;
            } else if (n < 0 && !SocketWouldBlock(LastSocketError())) {
                break;
            }
        }

        // Any thread can read this channel's data from the SSH socket, so time is all there
        // is to wait for; except for new data from `sock`.
        if (idle && to_channel.empty() && !sock_eof) {
            WaitSocket(sock, POLLIN, 2);
        } else if (idle) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    }
    CloseSocketHandle(sock);
    CloseChannel(ssh, channel);
}

TunnelConnection::~TunnelConnection() {
    Close();
}

void TunnelConnection::Start(const TunnelAuthParams& auth, const std::string& remote_host, int32_t remote_port,
                             int32_t local_port, bool bind_all, int32_t timeout_seconds) {
    attributes_.remote_host = remote_host;
    attributes_.remote_port = remote_port;
    attributes_.bind_addr = bind_all ? "0.0.0.0" : "127.0.0.1";

    OpenSshSession(auth, timeout_seconds, "Tunnel", ssh_, attributes_);

    std::string err;
    int port = local_port;
    listen_socket_ = ListenTcp(attributes_.bind_addr, port, err);
    if (!SocketValid(listen_socket_)) {
        throw IOException("Tunnel: " + err);
    }
    attributes_.local_port = port;
    attributes_.status = "Listening on port " + std::to_string(port);
    StartForwarding(ssh_);
    worker_thread_ = std::thread([this]() { WorkerFunction(); });

    // Probe the listener, so that success means a client can connect (FR-6).
    const socket_t probe = DialTcp("127.0.0.1", port, err, TimeoutMs(timeout_seconds));
    if (!SocketValid(probe)) {
        throw IOException("Tunnel: the local listener is not reachable: " + err +
                          ". Check that loopback connections aren't blocked.");
    }
    CloseSocketHandle(probe);
}

void TunnelConnection::Close() {
    // Every thread sees this and returns. They are joined before the session is freed,
    // because the channels they use point to it.
    ssh_.running.store(false);
    if (worker_thread_.joinable()) {
        worker_thread_.join();
    }
    workers_.JoinAll();
    CloseSocketHandle(listen_socket_);
    listen_socket_ = kInvalidSocket;
    CloseSshSession(ssh_);

    std::lock_guard<std::mutex> lock(attrs_mutex_);
    attributes_.status = kStatusClosed;
}

TunnelConnectionAttributes TunnelConnection::GetAttributes() const {
    std::lock_guard<std::mutex> lock(attrs_mutex_);
    return attributes_;
}

TunnelAuthParams TunnelAuthParams::FromContext(ClientContext& context, const std::string& secret_name) {
    // Lookup the secret under either registered type ('tunnel' | 'ssh_tunnel').
    // A missing secret is a HARD, actionable error — never the
    // silent localhost/agent default erpl used (BRD §8.2, NFR-3). Defaulting to an
    // anonymous localhost node hides the real mistake and produces confusing
    // downstream failures ("SSH user cannot be empty").
    auto secret_match = LookupTunnelSecret(context, secret_name);
    if (!secret_match.HasMatch()) {
        if (secret_name.empty()) {
            throw InvalidInputException(
                "Tunnel: no tunnel secret specified. Pass secret = '<name>' and create it "
                "first, e.g. CREATE SECRET s (TYPE ssh_tunnel, host '…', user '…', "
                "password '…'). Not defaulting to an anonymous localhost node.");
        }
        throw InvalidInputException(
            "Tunnel: secret '" + secret_name + "' not found. Create it with "
            "CREATE SECRET " + secret_name + " (TYPE ssh_tunnel, ssh_host '…', ssh_user '…', "
            "password '…' /* or private_key_path */). Not defaulting to an anonymous node.");
    }
    
    return ConvertTunnelSecretToAuthParams(dynamic_cast<const KeyValueSecret&>(secret_match.GetSecret()));
}

void TunnelConnection::WorkerFunction() {
    // Set by Start() before this thread existed, and not changed since.
    const std::string &remote_host = attributes_.remote_host;
    const int32_t remote_port = attributes_.remote_port;

    socket_t client = kInvalidSocket; // accepted, and waiting for its SSH channel
    bool lost = false;
    while (ssh_.running.load() && !lost) {
        if (SocketValid(client)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        } else if (WaitSocket(listen_socket_, POLLIN, 100)) {
            client = accept(listen_socket_, nullptr, nullptr);
            if (!SocketValid(client)) {
                // The client is already gone, or the process is out of descriptors. Neither
                // ends the tunnel; the pause keeps the second from spinning.
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
        }

        LIBSSH2_CHANNEL *channel = nullptr;
        int err = LIBSSH2_ERROR_EAGAIN; // = no answer from the server yet
        std::string detail;
        {
            std::lock_guard<std::mutex> lock(ssh_.mutex);
            if (SocketValid(client)) {
                channel = libssh2_channel_direct_tcpip_ex(ssh_.handle, remote_host.c_str(), remote_port, "127.0.0.1",
                                                          remote_port);
                err = libssh2_session_last_errno(ssh_.handle);
                detail = err == LIBSSH2_ERROR_TIMEOUT ? "no answer" : SshErrorDetail(ssh_.handle);
            }
            lost = !KeepSessionAlive(ssh_);
        }
        if (channel == nullptr && err == LIBSSH2_ERROR_EAGAIN) {
            continue;
        }
        if (channel == nullptr) {
            // The server refused, or did not answer within a minute: that ends this
            // connection. Anything else is an error of the session.
            lost = lost || (err != LIBSSH2_ERROR_CHANNEL_FAILURE && err != LIBSSH2_ERROR_TIMEOUT);
            CloseSocketHandle(client);
        } else if (!workers_.Start([this, client, channel]() { ForwardConnection(ssh_, channel, client); })) {
            CloseSocketHandle(client);
            CloseChannel(ssh_, channel);
        }
        client = kInvalidSocket;
        std::lock_guard<std::mutex> lock(attrs_mutex_);
        attributes_.error_message =
            channel != nullptr ? "" : remote_host + ":" + std::to_string(remote_port) + ": " + detail;
    }
    CloseSocketHandle(client);
    if (lost) {
        // Clients are refused from now on, instead of waiting for nothing.
        CloseSocketHandle(listen_socket_);
        listen_socket_ = kInvalidSocket;
        EndLostSession(ssh_, attrs_mutex_, attributes_);
    }
}

} // namespace duckdb
