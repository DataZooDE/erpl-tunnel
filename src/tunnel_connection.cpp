#include "tunnel_connection.hpp"
#include "tunnel_secret.hpp"
#include "ssh_host_key.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/main/secret/secret_manager.hpp"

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

void OpenSshSession(const TunnelAuthParams &auth, int32_t timeout_seconds, const std::string &label,
                    LIBSSH2_SESSION *&session, socket_t &sock, TunnelConnectionAttributes &attrs) {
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
    sock = DialTcp(auth.ssh_host, auth.ssh_port, err, timeout_ms);
    if (!SocketValid(sock)) {
        throw IOException(label + ": " + err + ". Check the host name and that the SSH server is "
                          "running and reachable.");
    }
    session = libssh2_session_init();
    if (session == nullptr) {
        throw IOException(label + ": could not initialise an SSH session.");
    }
    // Blocking with a bound timeout through handshake and login, so a hung server fails
    // inside the pragma.
    libssh2_session_set_timeout(session, timeout_ms);
    if (libssh2_session_handshake(session, sock) != 0) {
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

void CloseSshSession(LIBSSH2_SESSION *&session, socket_t &sock) {
    if (session != nullptr) {
        libssh2_session_set_blocking(session, 1);
        libssh2_session_set_timeout(session, 5000); // bound the disconnect
        libssh2_session_disconnect(session, "Shutdown");
        libssh2_session_free(session);
        session = nullptr;
    }
    CloseSocketHandle(sock);
    sock = kInvalidSocket;
}

TunnelConnection::~TunnelConnection() {
    Close();
}

void TunnelConnection::Start(const TunnelAuthParams& auth, const std::string& remote_host, int32_t remote_port,
                             int32_t local_port, bool bind_all, int32_t timeout_seconds) {
    attributes_.remote_host = remote_host;
    attributes_.remote_port = remote_port;
    attributes_.bind_addr = bind_all ? "0.0.0.0" : "127.0.0.1";

    OpenSshSession(auth, timeout_seconds, "Tunnel", session_, ssh_socket_, attributes_);
    // Switch the session to non-blocking mode before launching worker threads so
    // concurrent direct-tcpip opens and channel reads/writes never block inside
    // libssh2 while holding session_mutex_. Handshake and auth stay blocking.
    libssh2_session_set_blocking(session_, 0);
    libssh2_session_set_timeout(session_, 0);

    std::string err;
    int port = local_port;
    listen_socket_ = ListenTcp(attributes_.bind_addr, port, err);
    if (!SocketValid(listen_socket_)) {
        throw IOException("Tunnel: " + err);
    }
    attributes_.local_port = port;
    attributes_.status = "Listening on port " + std::to_string(port);
    is_running_.store(true);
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
    is_running_.store(false);

    // Deterministic teardown: the accept loop and every per-connection worker observe
    // is_running_ == false and return. We JOIN them (erpl detached on a timeout,
    // leaking threads and fds) — after Close() returns, no tunnel thread is still
    // executing (FR-5/§8.3).
    //
    // The joins MUST happen before the session is freed. ForwardData calls
    // libssh2_channel_read/write and libssh2_channel_free on channels that hold a
    // pointer back to the session, so freeing it first left every in-flight worker
    // dereferencing freed memory — a use-after-free on any close that had live
    // connections. Shutting the socket down here is what unblocks them promptly.
    if (SocketValid(ssh_socket_)) {
        ShutdownWrite(ssh_socket_);
    }
    if (worker_thread_.joinable()) {
        worker_thread_.join();
    }
    workers_.JoinAll();

    // Only now that no thread can touch them are the sockets and the session safe to
    // tear down.
    CloseSocketHandle(listen_socket_);
    listen_socket_ = kInvalidSocket;
    CloseSshSession(session_, ssh_socket_);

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

    while (is_running_.load()) {
        if (!WaitSocket(listen_socket_, POLLIN, 100)) {
            continue;
        }
        const socket_t client_sock = accept(listen_socket_, nullptr, nullptr);
        if (!SocketValid(client_sock)) {
            // The client is already gone, or the process is out of descriptors. Neither
            // ends the tunnel; the pause keeps the second from spinning.
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            continue;
        }

        // Open SSH direct-tcpip channel under session_mutex_. Because session_ is
        // non-blocking, direct_tcpip_ex returns nullptr with EAGAIN until the
        // server replies with CHANNEL_OPEN_CONFIRMATION; release the mutex
        // between retries so existing streams continue forwarding without stalling.
        LIBSSH2_CHANNEL* channel = nullptr;
        const auto open_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
        while (is_running_.load() && std::chrono::steady_clock::now() < open_deadline) {
            int last_err = 0;
            {
                std::lock_guard<std::mutex> lock(session_mutex_);
                channel = libssh2_channel_direct_tcpip_ex(session_,
                                                          remote_host.c_str(),
                                                          remote_port,
                                                          "127.0.0.1", remote_port);
                if (!channel) {
                    last_err = libssh2_session_last_errno(session_);
                }
            }
            if (channel) {
                break;
            }
            if (last_err != LIBSSH2_ERROR_EAGAIN) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }

        if (!channel) {
            {
                std::lock_guard<std::mutex> lock(attrs_mutex_);
                attributes_.error_message = "Failed to create SSH channel for port forwarding";
            }
            CloseSocketHandle(client_sock);
            continue;
        }

        if (!workers_.Start([this, client_sock, channel]() { ForwardData(client_sock, channel); })) {
            CloseSocketHandle(client_sock);
            std::lock_guard<std::mutex> lock(session_mutex_);
            libssh2_channel_free(channel);
        }
    }
}

void TunnelConnection::ForwardData(socket_t client_socket, LIBSSH2_CHANNEL* channel) {
    static constexpr size_t kBufferSize = 16384;
    char buffer[kBufferSize];
    bool client_eof = false;
    bool prev_active = false;

    // Retry non-blocking libssh2 channel control calls (send_eof, close, free)
    // on LIBSSH2_ERROR_EAGAIN while releasing session_mutex_ between attempts.
    // Bounded to 5s while running, capped to 1s once shutdown starts so Close()
    // never stalls on a dropped peer.
    auto retry_channel_op = [&](auto op, bool stop_on_shutdown) -> int {
        auto deadline = std::chrono::steady_clock::now() +
                        (is_running_.load() ? std::chrono::seconds(5) : std::chrono::seconds(1));
        bool teardown_capped = !is_running_.load();
        while (true) {
            const auto now = std::chrono::steady_clock::now();
            if (!is_running_.load()) {
                if (stop_on_shutdown) {
                    return LIBSSH2_ERROR_SOCKET_DISCONNECT;
                }
                if (!teardown_capped) {
                    const auto cap = now + std::chrono::seconds(1);
                    if (cap < deadline) {
                        deadline = cap;
                    }
                    teardown_capped = true;
                }
            }
            if (now >= deadline) {
                return LIBSSH2_ERROR_EAGAIN;
            }
            int rc = 0;
            int last_err = 0;
            {
                std::lock_guard<std::mutex> lock(session_mutex_);
                rc = op();
                if (rc < 0) {
                    last_err = libssh2_session_last_errno(session_);
                }
            }
            if (rc == 0 || (rc != LIBSSH2_ERROR_EAGAIN && last_err != LIBSSH2_ERROR_EAGAIN)) {
                return rc;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    };

    auto close_and_free_channel = [&]() {
        retry_channel_op([&]() { return libssh2_channel_close(channel); }, false);
        retry_channel_op([&]() { return libssh2_channel_free(channel); }, false);
    };

    SetSocketNonBlocking(client_socket);

    bool done = false;
    while (is_running_.load() && !done) {
        bool idle = true;

        // client -> channel. Polling and recv() stay strictly OUTSIDE session_mutex_.
        // Poll immediately when the previous iteration transferred data, or wait
        // 2ms when idle to avoid spinning without stalling keep-alive streams.
        if (!client_eof) {
            if (WaitSocket(client_socket, POLLIN, prev_active ? 0 : 2)) {
                const int bytes = SocketRecv(client_socket, buffer, sizeof(buffer));
                if (bytes == 0) {
                    // Propagate client half-close to SSH so responses are not truncated.
                    client_eof = true;
                    idle = false;
                    retry_channel_op([&]() { return libssh2_channel_send_eof(channel); }, true);
                } else if (bytes < 0) {
                    if (!SocketWouldBlock(LastSocketError())) {
                        break;
                    }
                } else {
                    idle = false;
                    size_t written = 0;
                    bool write_failed = false;
                    while (written < static_cast<size_t>(bytes) && is_running_.load()) {
                        ssize_t rc = 0;
                        int last_err = 0;
                        {
                            std::lock_guard<std::mutex> lock(session_mutex_);
                            rc = libssh2_channel_write(channel, buffer + written,
                                                       static_cast<size_t>(bytes) - written);
                            if (rc < 0) {
                                last_err = libssh2_session_last_errno(session_);
                            }
                        }
                        if (rc < 0) {
                            if (rc == LIBSSH2_ERROR_EAGAIN || last_err == LIBSSH2_ERROR_EAGAIN) {
                                std::this_thread::sleep_for(std::chrono::milliseconds(2));
                                continue;
                            }
                            write_failed = true;
                            break;
                        }
                        written += static_cast<size_t>(rc);
                    }
                    if (write_failed) {
                        break;
                    }
                }
            }
        }

        // channel -> client. Drain all immediately available bytes while releasing
        // session_mutex_ around SendAll() so multi-chunk responses stream at full speed.
        while (is_running_.load()) {
            ssize_t bytes_from_channel = 0;
            int read_err = 0;
            bool channel_eof = false;
            {
                std::lock_guard<std::mutex> lock(session_mutex_);
                bytes_from_channel = libssh2_channel_read(channel, buffer, sizeof(buffer));
                if (bytes_from_channel < 0) {
                    read_err = libssh2_session_last_errno(session_);
                } else if (bytes_from_channel == 0) {
                    channel_eof = (libssh2_channel_eof(channel) != 0);
                }
            }

            if (bytes_from_channel > 0) {
                idle = false;
                if (!SendAll(client_socket, buffer, static_cast<size_t>(bytes_from_channel), is_running_)) {
                    done = true;
                    break;
                }
                continue;
            }
            if (channel_eof) {
                ShutdownWrite(client_socket);
                done = true;
                break;
            }
            if (bytes_from_channel < 0 &&
                bytes_from_channel != LIBSSH2_ERROR_EAGAIN &&
                read_err != LIBSSH2_ERROR_EAGAIN) {
                done = true;
                break;
            }
            break;
        }

        prev_active = !idle;
        // When client_eof is set we skipped the poll, so yield briefly when idle.
        if (idle && client_eof) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    }

    CloseSocketHandle(client_socket);
    close_and_free_channel();
}

} // namespace duckdb
