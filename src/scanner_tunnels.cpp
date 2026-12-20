#include "scanner_tunnels.hpp"
#include "duckdb_compat.hpp"
#include "tunnel_manager.hpp"
#include "telemetry.hpp"
#include "quack_tunnel_banner.hpp"

namespace duckdb {

unique_ptr<FunctionData> ListTunnelsBind(ClientContext &context, TableFunctionBindInput &input, vector<LogicalType> &return_types, duckdb_compat::BindNames &names) {
    PostHogTelemetry::Instance().RecordFunctionCall("tunnels");
    
    return_types.push_back(LogicalType::BIGINT);    // tunnel_id
    return_types.push_back(LogicalType::VARCHAR);   // backend
    return_types.push_back(LogicalType::VARCHAR);   // direction
    return_types.push_back(LogicalType::VARCHAR);   // ssh_host
    return_types.push_back(LogicalType::INTEGER);   // ssh_port
    return_types.push_back(LogicalType::VARCHAR);   // ssh_user
    return_types.push_back(LogicalType::VARCHAR);   // remote_host
    return_types.push_back(LogicalType::INTEGER);   // remote_port
    return_types.push_back(LogicalType::INTEGER);   // local_port
    return_types.push_back(LogicalType::VARCHAR);   // bind_addr
    return_types.push_back(LogicalType::VARCHAR);   // local_host
    return_types.push_back(LogicalType::VARCHAR);   // status
    return_types.push_back(LogicalType::BOOLEAN);   // healthy

    names.emplace_back("tunnel_id");
    names.emplace_back("backend");
    names.emplace_back("direction");
    names.emplace_back("ssh_host");
    names.emplace_back("ssh_port");
    names.emplace_back("ssh_user");
    names.emplace_back("remote_host");
    names.emplace_back("remote_port");
    names.emplace_back("local_port");
    names.emplace_back("bind_addr");
    names.emplace_back("local_host");
    names.emplace_back("status");
    names.emplace_back("healthy");
    
    // Get the list of tunnels with detailed information from the tunnel manager
    std::vector<std::pair<int64_t, TunnelConnectionAttributes>> tunnels;
    if (g_tunnel_manager) {
        tunnels = g_tunnel_manager->ListTunnelsWithDetails();
    }
    
    auto bind_data = make_uniq<TunnelsBindData>(std::move(tunnels));
    return std::move(bind_data);
}

void ListTunnelsFunction(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
    auto &bind_data = data_p.bind_data->CastNoConst<TunnelsBindData>();
    
    if (!bind_data.HasMoreResults()) {
        return;
    }

    bind_data.FetchNextResult(output);
}

TableFunction CreateTunnelsTableFunction() {
    TableFunction list_tunnels("tunnels", {}, DATAZOO_GUARD(QUACK_TUNNEL_BANNER, ListTunnelsFunction),
                               DATAZOO_GUARD(QUACK_TUNNEL_BANNER, ListTunnelsBind));
    return list_tunnels;
}

} // namespace duckdb 