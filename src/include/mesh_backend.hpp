#pragma once

// MeshBackend — the C++ transport backend that drives whichever mesh shim the
// loader activated, via the C ABI (mesh_shim.h / MeshApi). One node per identity
// (secret), reused across tunnels (ADR-008). Dial returns an OS fd the port-forward
// engine pumps exactly like an SSH channel; Peers/Self return status JSON.

#include "duckdb.hpp"
#include "duckdb/function/table_function.hpp"
#include "mesh_loader.hpp"

#include <memory>
#include <mutex>
#include <string>

namespace duckdb {

class MeshBackend; // defined below

// Per-backend options parsed from a tunnel secret (backend != 'ssh').
struct MeshOptions {
    MeshKind kind = MeshKind::None;
    std::string auth_key;    // tailscale
    std::string setup_key;   // netbird
    std::string hostname;
    std::string tags;        // tailscale
    std::string groups;      // netbird
    std::string control_url; // tailscale (Headscale)
    std::string mgmt_url;    // netbird
    std::string state_dir;
    bool ephemeral = false;
    // quack_tunnel_shim_directory of the connection that built this backend; used if
    // this backend is what first activates the mesh in the process.
    std::string shim_directory;
};

// The connection's quack_tunnel_shim_directory ("" if unset). Read at activation
// time from the ClientContext, so SESSION/GLOBAL scope is respected.
std::string ShimDirectorySetting(ClientContext &context);

// Parse a mesh backend string ('tailscale'|'netbird') to a MeshKind, or None.
MeshKind ParseMeshKind(const std::string &backend);

// The mesh kind declared by a tunnel secret's 'backend' field (None for ssh/absent
// or a missing secret). Cheap: reads the secret, no activation.
MeshKind SecretMeshKind(ClientContext &context, const std::string &secret_name);

// Build (but do not activate) a MeshBackend from a mesh tunnel secret. Throws if the
// secret is missing or not a mesh secret.
std::shared_ptr<MeshBackend> MeshBackendFromSecret(ClientContext &context,
                                                   const std::string &secret_name);

class MeshBackend {
public:
    explicit MeshBackend(MeshOptions opts);
    virtual ~MeshBackend();

    MeshBackend(const MeshBackend &) = delete;
    MeshBackend &operator=(const MeshBackend &) = delete;

    // Activate the shim (lazy dlopen + latch) and bring the node up. Idempotent.
    // Throws an actionable exception on failure (bad key, control unreachable, …).
    virtual void EnsureUp();

    // Dial host:port on the mesh; returns a connected OS stream handle the caller
    // owns and closes (fd on Unix, Winsock SOCKET on Windows).
    MeshStream Dial(const std::string &host, int port);

    // Publish local_host:local_port on this node's mesh address at mesh_port.
    // Returns an opaque handle to pass to Unexport. Throws actionably on failure.
    virtual long Export(int mesh_port, const std::string &local_host, int local_port);
    virtual void Unexport(long export_handle) noexcept;

    // Peer-local status as JSON (array for peers, object for self). Brings the
    // node up if needed.
    std::string PeersJson();
    virtual std::string SelfJson();

    // Query live self status and report whether this node is currently online.
    // Returns false on empty status, parse error, or shim error.
    virtual bool IsOnline();

    MeshKind Kind() const { return opts_.kind; }

private:
    std::string LastError();

    MeshOptions opts_;
    const MeshApi *api_ = nullptr;
    long node_ = 0;
    bool up_ = false;
    std::mutex mu_;
};

// Registered SQL surface for mesh discovery.
TableFunction CreateTunnelPeersFunction();
TableFunction CreateTunnelSelfFunction();

// PRAGMA tunnel_mesh_activate('tailscale'|'netbird') — activate a mesh backend's
// shim (lazy dlopen + single-mesh latch) WITHOUT enrolling. Returns the active
// mesh kind, or raises the latch/not-in-build error. Primarily for exercising the
// loader and the single-mesh latch (ADR-011) deterministically.
struct PragmaFunction CreateMeshActivatePragma();

} // namespace duckdb
