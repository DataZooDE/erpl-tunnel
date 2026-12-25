#include "tunnel_manager.hpp"
#include "tunnel_connection.hpp"
#ifdef QUACK_TUNNEL_HAS_MESH
#include "mesh_backend.hpp"
#include "mesh_forwarder.hpp"
#endif

namespace duckdb {

TunnelManager::TunnelManager() : next_tunnel_id(1) {
}

TunnelManager::~TunnelManager() {
    CloseAllTunnels();
}

int64_t TunnelManager::CreateTunnel(const TunnelAuthParams &auth_params,
                                    const string &remote_host, int remote_port, int local_port,
                                    int timeout_seconds, bool bind_all) {
    int64_t tunnel_id = GenerateTunnelId();
    auto connection = std::make_shared<TunnelConnection>();
    connection->Start(auth_params, remote_host, remote_port, local_port, bind_all,
                      timeout_seconds); // throws actionably on failure
    {
        std::lock_guard<std::mutex> lock(tunnels_mutex);
        tunnels[tunnel_id] = std::make_shared<SshTunnelHandle>(std::move(connection));
    }
    return tunnel_id;
}

#ifdef QUACK_TUNNEL_HAS_MESH
int64_t TunnelManager::CreateMeshTunnel(std::shared_ptr<MeshBackend> backend,
                                        const string &remote_host, int remote_port, int local_port,
                                        int timeout_seconds, bool bind_all) {
    int64_t tunnel_id = GenerateTunnelId();
    auto fwd = std::make_shared<MeshForwarder>(std::move(backend), remote_host, remote_port,
                                               local_port, bind_all);
    fwd->Start(timeout_seconds); // throws actionably on failure
    {
        std::lock_guard<std::mutex> lock(tunnels_mutex);
        tunnels[tunnel_id] = std::move(fwd);
    }
    return tunnel_id;
}
#endif

#ifdef QUACK_TUNNEL_HAS_MESH
int64_t TunnelManager::CreateMeshExport(std::shared_ptr<MeshBackend> backend, int mesh_port,
                                        const string &local_host, int local_port) {
    int64_t tunnel_id = GenerateTunnelId();
    auto exporter = std::make_shared<MeshExporter>(std::move(backend), mesh_port,
                                                   local_host, local_port);
    exporter->Start(); // throws actionably on failure
    {
        std::lock_guard<std::mutex> lock(tunnels_mutex);
        tunnels[tunnel_id] = std::move(exporter);
    }
    return tunnel_id;
}
#endif

int64_t TunnelManager::CreateSshExport(const TunnelAuthParams &auth_params,
                                       const string &local_host, int local_port,
                                       const string &remote_bind_host, int remote_port,
                                       int timeout_seconds) {
    int64_t tunnel_id = GenerateTunnelId();
    auto exporter = std::make_shared<SshExporter>(auth_params, local_host, local_port,
                                                  remote_bind_host, remote_port);
    exporter->Start(timeout_seconds); // throws actionably on failure
    {
        std::lock_guard<std::mutex> lock(tunnels_mutex);
        tunnels[tunnel_id] = std::move(exporter);
    }
    return tunnel_id;
}

TunnelConnectionAttributes TunnelManager::GetTunnelAttributes(int64_t tunnel_id) const {
    std::shared_ptr<TunnelHandle> handle;
    {
        std::lock_guard<std::mutex> lock(tunnels_mutex);
        auto it = tunnels.find(tunnel_id);
        if (it == tunnels.end()) {
            return TunnelConnectionAttributes();
        }
        handle = it->second;
    }
    // Query outside tunnels_mutex so a live backend status check cannot block
    // CreateTunnel()/CloseTunnel().
    auto attrs = handle->GetAttributes();
    attrs.healthy = handle->IsHealthy();
    return attrs;
}

bool TunnelManager::CloseTunnel(int64_t tunnel_id) {
    // One lookup covers SSH, mesh and exported listeners alike.
    std::shared_ptr<TunnelHandle> to_close;
    {
        std::lock_guard<std::mutex> lock(tunnels_mutex);
        auto it = tunnels.find(tunnel_id);
        if (it == tunnels.end()) {
            return false; // unknown id is not an error, just "nothing to do"
        }
        to_close = it->second;
        tunnels.erase(it); // remove first so nothing else can act on it
    }
    // Close outside the lock: Close() joins threads and must not block the manager.
    try {
        to_close->Close();
    } catch (const std::exception &) {
        // Already unregistered; a failure to tear down cleanly must not propagate.
    }
    return true;
}

std::vector<std::pair<int64_t, TunnelConnectionAttributes>> TunnelManager::ListTunnelsWithDetails() const {
    std::vector<std::pair<int64_t, std::shared_ptr<TunnelHandle>>> snapshot;
    {
        std::unique_lock<std::mutex> lock(tunnels_mutex, std::try_to_lock);
        if (!lock.owns_lock()) {
            return {};
        }
        snapshot.reserve(tunnels.size());
        for (const auto &pair : tunnels) {
            snapshot.emplace_back(pair.first, pair.second);
        }
    }
    // Query outside tunnels_mutex so a live backend status check cannot block
    // CreateTunnel()/CloseTunnel().
    std::vector<std::pair<int64_t, TunnelConnectionAttributes>> result;
    result.reserve(snapshot.size());
    for (const auto &pair : snapshot) {
        auto attrs = pair.second->GetAttributes();
        attrs.healthy = pair.second->IsHealthy();
        result.emplace_back(pair.first, std::move(attrs));
    }
    return result;
}

void TunnelManager::CloseAllTunnels() {
    // Move the handles out under the lock, then close them without holding it —
    // Close() joins threads and could otherwise deadlock against anything that
    // needs the manager while shutting down.
    std::vector<std::shared_ptr<TunnelHandle>> to_close;
    {
        std::lock_guard<std::mutex> lock(tunnels_mutex);
        to_close.reserve(tunnels.size());
        for (auto &pair : tunnels) {
            to_close.push_back(pair.second);
        }
        tunnels.clear();
    }
    for (auto &h : to_close) {
        try {
            h->Close();
        } catch (const std::exception &) {
            // Best effort; keep closing the rest.
        }
    }
}

int64_t TunnelManager::GenerateTunnelId() {
    return next_tunnel_id++;
}

} // namespace duckdb 