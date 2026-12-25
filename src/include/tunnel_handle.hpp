#pragma once

// One uniform view of "a thing the tunnel manager holds".
//
// TunnelManager keeps one map keyed by this interface, not one map per transport, so
// every manager method handles every kind by construction rather than by whoever
// remembered to add another branch.

#include "tunnel_connection.hpp"

#include <memory>
#include <string>
#include <utility>

namespace duckdb {

class TunnelHandle {
public:
    virtual ~TunnelHandle() = default;

    // Tear down. Must be idempotent and must not return until every thread the
    // handle owns has been joined.
    virtual void Close() = 0;

    // The row shown by tunnels(). Every kind renders through the same struct.
    virtual TunnelConnectionAttributes GetAttributes() const = 0;

    // Is this still doing its job? For a listener that means "still listening",
    // NOT "has live connections" — an idle export is perfectly healthy.
    virtual bool IsActive() const = 0;

    // Structured health signal exposed as tunnels().healthy BOOLEAN.
    virtual bool IsHealthy() const { return IsActive(); }
};

// Adapts the SSH TunnelConnection.
class SshTunnelHandle : public TunnelHandle {
public:
    explicit SshTunnelHandle(std::shared_ptr<TunnelConnection> conn) : conn_(std::move(conn)) {}

    void Close() override { conn_->Close(); }
    TunnelConnectionAttributes GetAttributes() const override { return conn_->GetAttributes(); }
    bool IsActive() const override { return conn_->IsRunning(); }

private:
    std::shared_ptr<TunnelConnection> conn_;
};

} // namespace duckdb
