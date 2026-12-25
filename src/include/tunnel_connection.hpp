#pragma once

#include "duckdb.hpp"
#include "libssh2.h"

#include "socket_compat.hpp"

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace duckdb {

// Constants for default values
static constexpr int32_t kDefaultSshPort = 22;
static constexpr int32_t kDefaultTimeoutSeconds = 60;
static constexpr int32_t kMaxPortNumber = 65535;
static constexpr int32_t kMinPortNumber = 1;

// The user's timeout in milliseconds. Zero, negative and absurd values (which would
// overflow into a negative, i.e. infinite, timeout) mean the default.
inline int TimeoutMs(int32_t seconds) {
    return 1000 * (seconds > 0 && seconds <= 86400 ? seconds : kDefaultTimeoutSeconds);
}

// Authentication method constants
static constexpr const char* kAuthMethodPassword = "password";
static constexpr const char* kAuthMethodKey = "key";
static constexpr const char* kAuthMethodAgent = "agent";

// Status constants
static constexpr const char* kStatusClosed = "Closed";

/**
 * @brief Attributes describing a tunnel connection.
 * 
 * This struct contains all the configuration and status information
 * for an SSH tunnel connection.
 */
struct TunnelConnectionAttributes {
    // Which transport this tunnel uses: "ssh" | "tailscale" | "netbird".
    std::string backend{"ssh"};
    // Which way the tunnel points:
    //   "import" — we bind a local port and dial a service on the far side
    //   "export" — the far side can reach a service running here
    // Without this, tunnels() cannot distinguish the two and the row is ambiguous.
    std::string direction{"import"};
    std::string ssh_host;
    int32_t ssh_port{kDefaultSshPort};
    std::string ssh_user;
    std::string remote_host;
    int32_t remote_port{0};
    int32_t local_port{0};
    // Local listener bind address. Defaults to loopback (127.0.0.1) — a security
    // fix over erpl's INADDR_ANY (FR-2/ADR-006). "0.0.0.0" only via explicit opt-in.
    std::string bind_addr{"127.0.0.1"};
    // For an export: the local service being published. Unused for an import,
    // where the local side is just bind_addr:local_port.
    std::string local_host{"127.0.0.1"};
    std::string status;
    std::string error_message;
    // SSH only: the SHA256 fingerprint of the host key the server presented, its
    // type as `ssh-keygen -lf` labels it, and whether it was checked against a
    // pinned host_key_fingerprint (issue #16). Empty for mesh tunnels.
    std::string host_key_fingerprint;
    std::string host_key_type;
    bool host_key_verified{false};
    // Live health flag derived from tunnel handle state (active && !errored).
    bool healthy{false};

    bool operator==(const TunnelConnectionAttributes& other) const {
        return backend == other.backend &&
               direction == other.direction &&
               local_host == other.local_host &&
               ssh_host == other.ssh_host &&
               ssh_port == other.ssh_port &&
               ssh_user == other.ssh_user &&
               remote_host == other.remote_host &&
               remote_port == other.remote_port &&
               local_port == other.local_port &&
               bind_addr == other.bind_addr &&
               status == other.status &&
               error_message == other.error_message &&
               host_key_fingerprint == other.host_key_fingerprint &&
               host_key_type == other.host_key_type &&
               host_key_verified == other.host_key_verified &&
               healthy == other.healthy;
    }

    bool operator!=(const TunnelConnectionAttributes& other) const {
        return !(*this == other);
    }
};

/**
 * @brief Authentication parameters for tunnel connections.
 * 
 * This struct contains all the authentication information needed
 * to establish an SSH tunnel connection.
 */
struct TunnelAuthParams {
    std::string ssh_host;
    int32_t ssh_port{kDefaultSshPort};
    std::string ssh_user;
    std::string password;
    std::string private_key_path;
    std::string passphrase;
    std::string auth_method{kAuthMethodPassword};  // "password", "key", "agent"
    // Canonical "SHA256:<base64>" or empty when the secret does not pin one.
    std::string host_key_fingerprint;

    static TunnelAuthParams FromContext(ClientContext& context, const std::string& secret_name);
};

// The one way to an authenticated SSH session, for imports and exports: connect, handshake,
// check the host key, log in. Each step is bounded by the timeout. Throws actionably, with
// `label` in front. `session` and `sock` are the caller's from the first moment and are
// never closed here: on success and on failure the caller ends them with CloseSshSession().
// Fills the ssh_* and host_key_* fields of `attrs`.
void OpenSshSession(const TunnelAuthParams &auth, int32_t timeout_seconds, const std::string &label,
                    LIBSSH2_SESSION *&session, socket_t &sock, TunnelConnectionAttributes &attrs);
void CloseSshSession(LIBSSH2_SESSION *&session, socket_t &sock);

// libssh2's own description of the session's last error.
std::string SshErrorDetail(LIBSSH2_SESSION *session);

/**
 * @brief An SSH local forward (tunnel_import), using libssh2.
 * 
 * Thread Safety: Start() connects and logs in before any thread exists. From then on
 * every libssh2_* call on session_ is serialized under session_mutex_ with the session
 * in non-blocking mode and all polling/socket I/O kept outside the mutex. attributes_
 * is guarded by attrs_mutex_.
 */
class TunnelConnection {
public:
    TunnelConnection() = default;
    
    // Non-copyable and non-movable (owns mutexes and worker threads).
    TunnelConnection(const TunnelConnection&) = delete;
    TunnelConnection& operator=(const TunnelConnection&) = delete;
    TunnelConnection(TunnelConnection&&) = delete;
    TunnelConnection& operator=(TunnelConnection&&) = delete;
    
    ~TunnelConnection();

    // Connect to the SSH server, bind the local listener (local_port 0 = the OS picks a
    // port; loopback unless bind_all, FR-2/ADR-006) and start forwarding. Throws
    // actionably on failure. Returns once the listener accepts connections.
    void Start(const TunnelAuthParams& auth, const std::string& remote_host, int32_t remote_port,
               int32_t local_port, bool bind_all, int32_t timeout_seconds);
    void Close();
    bool IsRunning() const noexcept { return is_running_.load(); }
    TunnelConnectionAttributes GetAttributes() const;

private:
    void WorkerFunction();
    void ForwardData(socket_t client_socket, LIBSSH2_CHANNEL* channel);

    // SSH connection state. session_mutex_ guards every libssh2_* call once the
    // session enters non-blocking mode in Start(). Never held across polling,
    // local socket I/O, sleep_for(), or thread::join().
    LIBSSH2_SESSION* session_{nullptr};
    std::mutex session_mutex_;
    socket_t ssh_socket_{kInvalidSocket};
    socket_t listen_socket_{kInvalidSocket};
    std::atomic<bool> is_running_{false};
    
    // Connection attributes (leaf lock: never acquires another lock while held).
    mutable std::mutex attrs_mutex_;
    TunnelConnectionAttributes attributes_;
    
    // Accept loop, and one forwarding worker per connection. Close() joins them all.
    std::thread worker_thread_;
    ConnectionWorkers workers_;
};

} // namespace duckdb 