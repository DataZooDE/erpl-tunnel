#include "tunnel_connection.hpp"
#include "tunnel_secret.hpp"
#include "ssh_host_key.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/main/secret/secret_manager.hpp"

#include "socket_compat.hpp"

#include <chrono>
#include <mutex>
#include <fstream>
#include <iostream>
#include <sstream>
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

TunnelConnection::TunnelConnection() {
    EnsureSshSubsystem();
}

TunnelConnection::~TunnelConnection() {
    Close();
}

void TunnelConnection::ValidateConnectionParameters(const std::string& ssh_host, int32_t ssh_port,
                                                   const std::string& ssh_user, const std::string& remote_host,
                                                   int32_t remote_port, int32_t local_port) const {
    if (ssh_host.empty()) {
        throw InvalidInputException(
            "SSH host is empty. Set it on the secret, e.g. "
            "CREATE SECRET s (TYPE ssh_tunnel, host 'bastion.example.com', user 'jump', password '…');");
    }
    
    if (ssh_port < kMinPortNumber || ssh_port > kMaxPortNumber) {
        throw InvalidInputException("SSH port must be between " + std::to_string(kMinPortNumber) + 
                                   " and " + std::to_string(kMaxPortNumber));
    }
    
    if (ssh_user.empty()) {
        throw InvalidInputException("SSH user cannot be empty");
    }
    
    if (remote_host.empty()) {
        throw InvalidInputException("Remote host cannot be empty");
    }
    
    if (remote_port < kMinPortNumber || remote_port > kMaxPortNumber) {
        throw InvalidInputException("Remote port must be between " + std::to_string(kMinPortNumber) + 
                                   " and " + std::to_string(kMaxPortNumber));
    }
    
    // local_port == 0 requests an OS-assigned ephemeral loopback port.
    if (local_port < 0 || local_port > kMaxPortNumber) {
        throw InvalidInputException("Local port must be between 0 and " +
                                   std::to_string(kMaxPortNumber) +
                                   " (0 selects an OS-assigned ephemeral port)");
    }
}

bool TunnelConnection::TestTunnelConnection(int32_t timeout_seconds) {
    const auto start_time = std::chrono::steady_clock::now();
    const auto timeout_duration = std::chrono::seconds(timeout_seconds);
    
    while (std::chrono::steady_clock::now() - start_time < timeout_duration) {
        // Check if the tunnel worker is running and has started listening
        if (!is_running_.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            continue;
        }
        
        // Try to connect to the local port
        const int32_t test_socket = socket(AF_INET, SOCK_STREAM, 0);
        if (test_socket < 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            continue;
        }
        
        // Set socket to non-blocking for timeout
#ifdef WIN32
        u_long non_blocking = 1;
        ioctlsocket(test_socket, FIONBIO, &non_blocking);
#else
        const int flags = fcntl(test_socket, F_GETFL, 0);
        fcntl(test_socket, F_SETFL, flags | O_NONBLOCK);
#endif
        
        const int32_t local_port = GetAttributes().local_port;
        sockaddr_in test_addr{};
        test_addr.sin_family = AF_INET;
        test_addr.sin_port = htons(static_cast<uint16_t>(local_port));
        test_addr.sin_addr.s_addr = inet_addr("127.0.0.1");
        
        const int connect_result = connect(test_socket, reinterpret_cast<struct sockaddr*>(&test_addr), sizeof(test_addr));
        if (connect_result == 0) {
            // Connection successful immediately
            CloseSocket(test_socket);
            return true;
        }
        
        if (SocketConnectInProgress(LastSocketError())) {
            // Connection in progress, wait for it to complete
            fd_set write_fds;
            FD_ZERO(&write_fds);
            FD_SET(test_socket, &write_fds);
            
            timeval tv{};
            tv.tv_sec = 1;  // 1 second timeout for each attempt
            tv.tv_usec = 0;
            
            const int select_result = select(test_socket + 1, nullptr, &write_fds, nullptr, &tv);
            if (select_result > 0) {
            // Check if connection was successful
#ifdef WIN32
            char error = 0;
            int len = sizeof(error);
            if (getsockopt(test_socket, SOL_SOCKET, SO_ERROR, &error, &len) == 0 && error == 0) {
#else
            int error = 0;
            socklen_t len = sizeof(error);
            if (getsockopt(test_socket, SOL_SOCKET, SO_ERROR, &error, &len) == 0 && error == 0) {
#endif
                    CloseSocket(test_socket);
                    return true;
                }
            }
        }
        
        CloseSocket(test_socket);
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    
    return false;
}

void TunnelConnection::Connect(const std::string& ssh_host, int32_t ssh_port, const std::string& ssh_user,
                              const std::string& remote_host, int32_t remote_port, int32_t local_port) {
    // Validate input parameters
    ValidateConnectionParameters(ssh_host, ssh_port, ssh_user, remote_host, remote_port, local_port);
    
    // Store connection attributes
    attributes_.ssh_host = ssh_host;
    attributes_.ssh_port = ssh_port;
    attributes_.ssh_user = ssh_user;
    attributes_.remote_host = remote_host;
    attributes_.remote_port = remote_port;
    attributes_.local_port = local_port;
    
    // Resolve the SSH host with getaddrinfo — handles hostnames (not just IPv4
    // literals) and IPv6, replacing erpl's inet_addr + IPv4-only gethostbyname
    // (FR-9). Try each returned address until one connects.
    struct addrinfo hints{};
    hints.ai_family = AF_UNSPEC;     // IPv4 or IPv6
    hints.ai_socktype = SOCK_STREAM;
    struct addrinfo *res = nullptr;
    const std::string port_str = std::to_string(ssh_port);
    const int gai = getaddrinfo(ssh_host.c_str(), port_str.c_str(), &hints, &res);
    if (gai != 0 || res == nullptr) {
        attributes_.error_message = "Failed to resolve host: " + ssh_host;
        throw IOException("Tunnel: could not resolve SSH host '" + ssh_host + "': " +
                          std::string(gai_strerror(gai)) + ". Check the host name and DNS.");
    }

    ssh_socket_ = -1;
    for (struct addrinfo *ai = res; ai != nullptr; ai = ai->ai_next) {
        const int32_t sock = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (sock < 0) {
            continue;
        }
        if (connect(sock, ai->ai_addr, static_cast<socklen_t>(ai->ai_addrlen)) == 0) {
            ssh_socket_ = sock;
            break;
        }
        CloseSocket(sock);
    }
    freeaddrinfo(res);

    if (ssh_socket_ < 0) {
        attributes_.error_message = "Failed to connect to SSH host: " + ssh_host + ":" + std::to_string(ssh_port);
        throw IOException("Tunnel: failed to connect to SSH host '" + ssh_host + ":" +
                          std::to_string(ssh_port) + "'. Check the SSH server is running and reachable.");
    }

    // Initialize SSH session
    session_ = libssh2_session_init();
    if (!session_) {
        attributes_.error_message = "Failed to initialize SSH session";
        CloseSocket(ssh_socket_);
        throw IOException("Failed to initialize SSH session. libssh2 may not be properly installed.");
    }
    
    // Perform SSH handshake
    const int handshake_result = libssh2_session_handshake(session_, ssh_socket_);
    if (handshake_result != 0) {
        attributes_.error_message = "SSH handshake failed";
        CloseSocket(ssh_socket_);
        throw IOException("SSH handshake failed. The server may not support SSH or the connection was interrupted.");
    }

    // Verify the server's host key BEFORE anything authenticates (issue #16): on a
    // mismatch the session is torn down here, so the caller never gets to send a
    // password or offer a key to whoever answered.
    try {
        attributes_.host_key_type = HostKeyTypeLabel(session_);
        attributes_.host_key_fingerprint =
            VerifyHostKey(session_, expected_host_key_fingerprint_, ssh_host, ssh_port, "Tunnel");
        attributes_.host_key_verified = !expected_host_key_fingerprint_.empty();
    } catch (const std::exception &e) {
        attributes_.error_message = e.what();
        libssh2_session_disconnect(session_, "Host key verification failed");
        libssh2_session_free(session_);
        session_ = nullptr;
        CloseSocket(ssh_socket_);
        ssh_socket_ = -1;
        throw;
    }

    // Authentication will be handled by the calling code
    is_connected_ = true;
    attributes_.status = kStatusConnected;
}

void TunnelConnection::StartWorker() {
    if (!session_) {
        has_error_.store(true);
        throw IOException("Tunnel: no SSH session available to start forwarding.");
    }
    // Switch the session to non-blocking mode before launching worker threads so
    // concurrent direct-tcpip opens and channel reads/writes never block inside
    // libssh2 while holding session_mutex_. Handshake and auth stay blocking.
    {
        std::lock_guard<std::mutex> lock(session_mutex_);
        libssh2_session_set_blocking(session_, 0);
        libssh2_session_set_timeout(session_, 0);
    }

    has_error_.store(false);
    listener_ready_.store(false);
    is_running_.store(true);

    std::promise<std::string> bind_promise;
    auto bind_future = bind_promise.get_future();
    worker_thread_ = std::thread([this, p = std::move(bind_promise)]() mutable {
        WorkerFunction(std::move(p));
    });

    // Wait synchronously for bind(), getsockname(), and listen() so local_port
    // (especially when requested as 0) is populated before StartWorker() returns.
    const std::string bind_error = bind_future.get();
    if (!bind_error.empty()) {
        is_running_.store(false);
        if (worker_thread_.joinable()) {
            worker_thread_.join();
        }
        throw IOException(bind_error);
    }
}

void TunnelConnection::StopWorker() {
    is_running_.store(false);
    listener_ready_.store(false);
    if (worker_thread_.joinable()) {
        worker_thread_.join();
    }
}

void TunnelConnection::Close() {
    is_running_.store(false);
    listener_ready_.store(false);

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
    if (ssh_socket_ >= 0) {
        ShutdownWrite(ssh_socket_);
    }
    if (worker_thread_.joinable()) {
        worker_thread_.join();
    }
    std::vector<ForwardWorker> pending;
    {
        std::lock_guard<std::mutex> lock(forward_threads_mutex_);
        pending.swap(forward_threads_);
    }
    for (auto &w : pending) {
        if (w.thread.joinable()) {
            w.thread.join();
        }
    }

    // Only now that no thread can touch it is the session safe to tear down.
    {
        std::lock_guard<std::mutex> lock(session_mutex_);
        if (session_) {
            libssh2_session_set_blocking(session_, 1);
            libssh2_session_set_timeout(session_, 5000); // bound the disconnect
            libssh2_session_disconnect(session_, "Shutdown");
            libssh2_session_free(session_);
            session_ = nullptr;
        }
    }
    if (ssh_socket_ >= 0) {
        CloseSocket(ssh_socket_);
        ssh_socket_ = -1;
    }

    is_connected_.store(false);
    std::lock_guard<std::mutex> lock(attrs_mutex_);
    attributes_.status = kStatusClosed;
    attributes_.healthy = false;
}

bool TunnelConnection::IsConnected() const noexcept {
    return is_connected_.load() && is_running_.load();
}

bool TunnelConnection::IsHealthy() const noexcept {
    return is_connected_.load() && is_running_.load() && listener_ready_.load() && !has_error_.load();
}

TunnelConnectionAttributes TunnelConnection::GetAttributes() const noexcept {
    std::lock_guard<std::mutex> lock(attrs_mutex_);
    TunnelConnectionAttributes copy = attributes_;
    copy.healthy = IsHealthy();
    return copy;
}

std::string TunnelConnection::GetStatus() const noexcept {
    std::lock_guard<std::mutex> lock(attrs_mutex_);
    return attributes_.status;
}

std::string TunnelConnection::GetErrorMessage() const noexcept {
    std::lock_guard<std::mutex> lock(attrs_mutex_);
    return attributes_.error_message;
}

TunnelAuthParams TunnelAuthParams::FromContext(ClientContext& context, const std::string& secret_name) {
    TunnelAuthParams auth_params;
    
    // Lookup the secret under either registered type ('tunnel' | 'ssh_tunnel').
    // A missing secret is a HARD, actionable error — never the
    // silent localhost/agent default erpl used (BRD §8.2, NFR-3). Defaulting to an
    // anonymous localhost node hides the real mistake and produces confusing
    // downstream failures ("SSH user cannot be empty").
    auto secret_match = LookupTunnelSecret(context, secret_name);
    if (!secret_match.HasMatch()) {
        if (secret_name.empty() || secret_name == "*") {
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
    
    // Cast to KeyValueSecret
    const auto& duck_secret = dynamic_cast<const KeyValueSecret&>(secret_match.GetSecret());
    auth_params = ConvertTunnelSecretToAuthParams(duck_secret);
    
    return auth_params;
}

std::string TunnelAuthParams::ToString() const {
    return "TunnelAuthParams{ssh_host='" + ssh_host + "', ssh_port=" + std::to_string(ssh_port) + 
           ", ssh_user='" + ssh_user + "', auth_method='" + auth_method + "'}";
}

std::shared_ptr<TunnelConnection> TunnelAuthParams::Connect(const std::string& remote_host, int32_t remote_port, int32_t local_port) {
    auto connection = std::make_shared<TunnelConnection>();
    connection->SetExpectedHostKeyFingerprint(host_key_fingerprint);
    connection->Connect(ssh_host, ssh_port, ssh_user, remote_host, remote_port, local_port);
    
    // Authenticate based on the auth method
    bool auth_success = false;
    if (auth_method == kAuthMethodPassword && !password.empty()) {
        auth_success = connection->AuthenticateWithPassword(password);
    } else if (auth_method == kAuthMethodKey && !private_key_path.empty()) {
        auth_success = connection->AuthenticateWithKey(private_key_path, passphrase);
    } else if (auth_method == kAuthMethodAgent) {
        auth_success = connection->AuthenticateWithAgent();
    }
    
    if (!auth_success) {
        throw IOException("Failed to authenticate tunnel connection: " + connection->GetErrorMessage());
    }
    
    return connection;
}

bool TunnelConnection::AuthenticateWithPassword(const std::string& password) {
    if (!session_) {
        attributes_.error_message = "No SSH session available for authentication";
        return false;
    }
    
    const int auth_result = libssh2_userauth_password(session_, attributes_.ssh_user.c_str(), password.c_str());
    if (auth_result != 0) {
        attributes_.error_message = "SSH password authentication failed. Check username and password.";
        return false;
    }
    
    attributes_.status = kStatusAuthenticated;
    return true;
}

bool TunnelConnection::AuthenticateWithKey(const std::string& private_key_path, const std::string& passphrase) {
    if (!session_) {
        attributes_.error_message = "No SSH session available for key authentication";
        return false;
    }
    
    // Read private key file
    std::ifstream key_file(private_key_path);
    if (!key_file.is_open()) {
        attributes_.error_message = "Failed to open private key file: " + private_key_path;
        return false;
    }
    
    std::stringstream key_buffer;
    key_buffer << key_file.rdbuf();
    const std::string private_key = key_buffer.str();
    
    int auth_result;
    if (passphrase.empty()) {
        auth_result = libssh2_userauth_publickey_frommemory(session_, attributes_.ssh_user.c_str(), 
                                                           attributes_.ssh_user.length(),
                                                           nullptr, 0,
                                                           private_key.c_str(), private_key.length(),
                                                           nullptr);
    } else {
        auth_result = libssh2_userauth_publickey_frommemory(session_, attributes_.ssh_user.c_str(), 
                                                           attributes_.ssh_user.length(),
                                                           nullptr, 0,
                                                           private_key.c_str(), private_key.length(),
                                                           passphrase.c_str());
    }
    
    if (auth_result != 0) {
        attributes_.error_message = "SSH key authentication failed. Check if the private key is valid and the passphrase is correct.";
        return false;
    }
    
    attributes_.status = kStatusAuthenticated;
    return true;
}

bool TunnelConnection::AuthenticateWithAgent() {
    if (!session_) {
        attributes_.error_message = "No SSH session available for agent authentication";
        return false;
    }
    
    // SSH-agent auth is not implemented (erpl left it stubbed). Fail with an
    // actionable message that names the supported alternatives — never a silent
    // false that surfaces later as a generic "authentication failed" (FR-8).
    attributes_.error_message =
        "SSH agent authentication is not supported. Use auth_method 'key' or 'password' "
        "instead (set private_key_path/passphrase, or password, on the secret).";
    return false;
}

void TunnelConnection::ReapFinishedWorkers() {
    std::vector<std::thread> finished;
    {
        std::lock_guard<std::mutex> lock(forward_threads_mutex_);
        for (auto it = forward_threads_.begin(); it != forward_threads_.end();) {
            if (it->done->load()) {
                finished.push_back(std::move(it->thread));
                it = forward_threads_.erase(it);
            } else {
                ++it;
            }
        }
    }
    for (auto &t : finished) {
        if (t.joinable()) {
            t.join();
        }
    }
}

void TunnelConnection::WorkerFunction(std::promise<std::string> bind_promise) {
    int32_t requested_local_port = 0;
    std::string bind_addr;
    std::string remote_host;
    int32_t remote_port = 0;
    {
        std::lock_guard<std::mutex> lock(attrs_mutex_);
        requested_local_port = attributes_.local_port;
        bind_addr = attributes_.bind_addr;
        remote_host = attributes_.remote_host;
        remote_port = attributes_.remote_port;
        attributes_.status = "Starting tunnel on port " + std::to_string(requested_local_port);
    }

    auto fail_bind = [&](const std::string &err) {
        has_error_.store(true);
        listener_ready_.store(false);
        is_running_.store(false);
        {
            std::lock_guard<std::mutex> lock(attrs_mutex_);
            attributes_.error_message = err;
            attributes_.status = kStatusError;
            attributes_.healthy = false;
        }
        bind_promise.set_value(err);
    };

    // Create listening socket
    const int32_t listen_sock = socket(AF_INET, SOCK_STREAM, 0);
    if (listen_sock < 0) {
        fail_bind("Failed to create listening socket for tunnel");
        return;
    }
    
    // Set socket to non-blocking to allow for graceful shutdown
#ifdef WIN32
    u_long non_blocking = 1;
    ioctlsocket(listen_sock, FIONBIO, &non_blocking);
#else
    const int flags = fcntl(listen_sock, F_GETFL, 0);
    fcntl(listen_sock, F_SETFL, flags | O_NONBLOCK);
#endif
    
    // Allow quick re-bind after a previous tunnel on the same port was closed.
    int reuse = 1;
    setsockopt(listen_sock, SOL_SOCKET, SO_REUSEADDR,
               reinterpret_cast<const char *>(&reuse), sizeof(reuse));

    sockaddr_in listen_addr{};
    listen_addr.sin_family = AF_INET;
    listen_addr.sin_port = htons(static_cast<uint16_t>(requested_local_port));
    // Bind loopback by default (FR-2/ADR-006); INADDR_ANY only on explicit opt-in.
    listen_addr.sin_addr.s_addr = inet_addr(bind_addr.c_str());

    if (bind(listen_sock, reinterpret_cast<struct sockaddr*>(&listen_addr), sizeof(listen_addr)) != 0) {
        CloseSocket(listen_sock);
        fail_bind("Failed to bind to port " + std::to_string(requested_local_port) +
                  ". Port may be in use or insufficient permissions.");
        return;
    }

    // Read back the actual bound port so local_port=0 exposes the OS-assigned
    // ephemeral port immediately when StartWorker() returns.
    sockaddr_in bound_addr{};
    socklen_t bound_len = sizeof(bound_addr);
    if (getsockname(listen_sock, reinterpret_cast<struct sockaddr*>(&bound_addr), &bound_len) != 0) {
        CloseSocket(listen_sock);
        fail_bind("Failed to determine bound local port for tunnel");
        return;
    }
    const int32_t actual_port = ntohs(bound_addr.sin_port);
    if (actual_port <= 0) {
        CloseSocket(listen_sock);
        fail_bind("OS returned invalid bound local port 0 for tunnel");
        return;
    }
    
    if (listen(listen_sock, 16) != 0) {
        CloseSocket(listen_sock);
        fail_bind("Failed to listen on port " + std::to_string(actual_port));
        return;
    }

    {
        std::lock_guard<std::mutex> lock(attrs_mutex_);
        attributes_.local_port = actual_port;
        attributes_.status = kStatusListening + std::string(" on port ") + std::to_string(actual_port);
    }
    listener_ready_.store(true);
    bind_promise.set_value("");
    
    while (is_running_.load()) {
        // Use select with timeout to make accept non-blocking
        fd_set read_fds;
        FD_ZERO(&read_fds);
        FD_SET(listen_sock, &read_fds);
        
        timeval tv{};
        tv.tv_sec = 0;
        tv.tv_usec = 100000; // 100ms timeout
        
        const int select_result = select(listen_sock + 1, &read_fds, nullptr, nullptr, &tv);
        if (select_result < 0) {
            has_error_.store(true);
            break;
        } else if (select_result == 0) {
            continue;
        }
        
        // Accept connection
        const int32_t client_sock = accept(listen_sock, nullptr, nullptr);
        if (client_sock < 0) {
            if (SocketWouldBlock(LastSocketError())) {
                continue;
            }
            has_error_.store(true);
            break;
        }
        
        if (!is_running_.load()) {
            CloseSocket(client_sock);
            break;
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
                if (!session_) {
                    break;
                }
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
            CloseSocket(client_sock);
            continue;
        }

        // Opportunistically reap finished forwarding workers so long-lived tunnels
        // do not accumulate dead threads.
        ReapFinishedWorkers();
        auto done = std::make_shared<std::atomic<bool>>(false);
        std::thread t([this, channel, client_sock, done]() {
            ForwardData(client_sock, channel);
            done->store(true);
        });
        {
            std::lock_guard<std::mutex> lock(forward_threads_mutex_);
            forward_threads_.push_back(ForwardWorker{std::move(t), std::move(done)});
        }
    }
    
    CloseSocket(listen_sock);
    listener_ready_.store(false);
    is_running_.store(false);
    std::lock_guard<std::mutex> lock(attrs_mutex_);
    attributes_.status = has_error_.load() ? kStatusError : "Tunnel stopped";
    attributes_.healthy = false;
}

void TunnelConnection::ForwardData(int32_t client_socket, LIBSSH2_CHANNEL* channel) {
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
                if (!session_) {
                    return LIBSSH2_ERROR_SOCKET_DISCONNECT;
                }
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
    if (!SocketFitsInFdSet(client_socket)) {
        CloseSocket(client_socket);
        close_and_free_channel();
        return;
    }

    bool done = false;
    while (is_running_.load() && !done) {
        bool idle = true;

        // client -> channel. select() and recv() stay strictly OUTSIDE session_mutex_.
        // Poll immediately when the previous iteration transferred data, or wait
        // 2ms when idle to avoid spinning without stalling keep-alive streams.
        if (!client_eof) {
            fd_set fds;
            FD_ZERO(&fds);
            FD_SET(client_socket, &fds);
            timeval tv{0, prev_active ? 0 : 2000};
            if (select(SelectNfds(client_socket, client_socket), &fds, nullptr, nullptr, &tv) > 0) {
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
        // When client_eof is set we skipped select(), so yield briefly when idle.
        if (idle && client_eof) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    }

    CloseSocket(client_socket);
    close_and_free_channel();
}

int32_t TunnelConnection::CreateSocket() {
    return socket(AF_INET, SOCK_STREAM, 0);
}

void TunnelConnection::CloseSocket(int32_t socket) noexcept {
    if (socket >= 0) {
#ifdef WIN32
        closesocket(socket);
#else
        close(socket);
#endif
    }
}

} // namespace duckdb 