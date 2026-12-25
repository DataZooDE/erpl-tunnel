#define DUCKDB_EXTENSION_MAIN

#include "duckdb.hpp"
#include "duckdb_compat.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/parsed_data/create_table_function_info.hpp"
#include "duckdb/parser/parsed_data/create_pragma_function_info.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "tunnel_manager.hpp"
#include "tunnel_secret.hpp"
#include "quack_tunnel_extension.hpp"
#include "pragma_tunnel_create.hpp"
#include "pragma_tunnel_export.hpp"
#include "pragma_tunnel_close.hpp"
#include "pragma_tunnel_close_all.hpp"
#include "scanner_tunnels.hpp"
#include "shim_cache.hpp"
#ifdef QUACK_TUNNEL_HAS_MESH
#include "mesh_backend.hpp"
#endif
#include "telemetry_duckdb.hpp"
#include "quack_tunnel_banner.hpp"

// Needed for OPENSSL_init_ssl / OPENSSL_INIT_NO_ATEXIT
#include <openssl/ssl.h>

#if defined(__linux__) || defined(__APPLE__)
#include <dlfcn.h>
#endif

// Windows headers may redefine macros after our tracing.hpp include
#ifdef _WIN32
#ifdef DEBUG
    #undef DEBUG
#endif
#ifdef INFO
    #undef INFO
#endif
#ifdef WARN
    #undef WARN
#endif
#ifdef ERROR
    #undef ERROR
#endif
#ifdef TRACE
    #undef TRACE
#endif
#ifdef NONE
    #undef NONE
#endif
#ifdef CONSOLE
    #undef CONSOLE
#endif
#endif

namespace duckdb {

// Global tunnel manager instance. Created once per process, not per LOAD: replacing it
// closed the tunnels that other databases of the process were using.
std::unique_ptr<TunnelManager> g_tunnel_manager = std::make_unique<TunnelManager>();

// CalVer version, matching the erpl / erpl-web scheme: git tags are vYYYY.MM.DD
// (with an optional .N for same-day re-releases) and the same YYYY.MM.DD string is
// stamped on telemetry (SetProduct + CaptureExtensionLoad). Bump on release.
static constexpr const char *QUACK_TUNNEL_VERSION = "2026.12.20";

} // namespace duckdb

// Deliberately outside namespace duckdb: the banner library is DuckDB-agnostic
// (the same header serves erpl-adt and flapi), and keeping the object in the
// global namespace lets guarded translation units refer to it without dragging
// duckdb:: into the banner's own template machinery.
const datazoo::BannerInfo QUACK_TUNNEL_BANNER {"quack_tunnel", duckdb::QUACK_TUNNEL_VERSION,
                                              "https://github.com/DataZooDE/quack-tunnel"};

namespace duckdb {

static void OnTelemetryEnabled(ClientContext &context, SetScope scope, Value &parameter)
{
    PostHogTelemetry::Instance().SetEnabled(parameter.GetValue<bool>());
}

static void OnAPIKey(ClientContext &context, SetScope scope, Value &parameter)
{
    PostHogTelemetry::Instance().SetAPIKey(parameter.GetValue<string>());
}

// Validation only. The value is read from the activating connection when a mesh
// is first activated (ShimDirectorySetting), so its scope is respected and a value
// that never passed through SET is honoured as well.
static void OnShimDirectory(ClientContext &context, SetScope scope, Value &parameter)
{
    if (parameter.IsNull()) {
        return;
    }
    const auto dir = parameter.GetValue<string>();
    if (!quack_tunnel::IsAbsoluteShimDirectory(dir)) {
        throw InvalidInputException("Tunnel: quack_tunnel_shim_directory must be an absolute path (got '" + dir +
                                    "'). Use the full path of a directory only this user can write to.");
    }
}

static void RegisterConfiguration(ExtensionLoader &loader)
{
    auto &instance = loader.GetDatabaseInstance();
    auto &config = DBConfig::GetConfig(instance);
    config.AddExtensionOption("erpl_telemetry_enabled", "Enable ERPL telemetry, see https://erpl.io/telemetry for details.", 
                              LogicalType::BOOLEAN, Value(true), OnTelemetryEnabled);
    config.AddExtensionOption("erpl_telemetry_key", "Telemetry key, see https://erpl.io/telemetry for details.", LogicalType::VARCHAR,
                              Value("phc_t3wwRLtpyEmLHYaZCSszG0MqVr74J6wnCrj9D41zk2t"), OnAPIKey);
    config.AddExtensionOption("quack_tunnel_shim_directory",
                              "Directory the mesh (Tailscale/NetBird) shim is extracted to before it is loaded. "
                              "Empty (default): /tmp on Linux/macOS, %LOCALAPPDATA%\\DataZoo\\quack-tunnel\\shims "
                              "on Windows. Set it when /tmp is mounted noexec; the directory must exist, be "
                              "writable and allow executable mappings; on Linux/macOS it must be owned by this user "
                              "or root and not writable by others (unless sticky). Absolute paths only. The "
                              "mesh shim is loaded once per process: the value of the connection that first "
                              "activates a mesh is the one used, so SET GLOBAL it before then.",
                              LogicalType::VARCHAR, Value(""), OnShimDirectory);
    datazoo::RegisterBannerOption(loader);
}

// Registers a pragma, replacing any entry that already holds the name.
//
// ExtensionLoader::RegisterFunction(PragmaFunction) leaves CreateInfo::on_conflict at its
// ERROR_ON_CONFLICT default, so a name already in the catalog aborts the whole LOAD with
// "Pragma Function with name ... already exists!".
//
// That matters during the migration off erpl's bundled tunnel. erpl >= the release that
// dropped it registers deprecation stubs under these same names, pointing callers here. A
// user who does `LOAD erpl` and then follows that message with `LOAD quack_tunnel` would
// otherwise hit the abort -- the migration path the message itself recommends. Replacing
// is correct in that situation and harmless otherwise: this extension is the owner of
// these names.
// The `descriptions` argument is what makes a pragma self-documenting in
// duckdb_functions(). ExtensionLoader exposes no RegisterFunction overload taking a
// CreatePragmaFunctionInfo, which is why extensions generally believe pragmas cannot
// carry metadata -- but CreatePragmaFunctionInfo derives from CreateFunctionInfo, and
// duckdb_functions() extracts PRAGMA_FUNCTION_ENTRY through the same generic
// ExtractFunctionData path as every other function type. Because this helper already
// bypasses the loader and builds the info itself, attaching the metadata is free.
//
// On parameter_names: leave it EMPTY for a pragma whose arguments are all NAMED
// parameters. duckdb_functions() replaces the whole parameter list when
// parameter_names is non-empty, iterating over parameter_types -- which for a pragma
// holds the positional arguments followed by the named ones -- and fills any shortfall
// with "col1", "col2". Naming only the positional arguments would therefore overwrite
// the named-parameter names DuckDB already reports correctly. Set it only where the
// pragma genuinely takes positional arguments.
static void RegisterPragmaReplacing(ExtensionLoader &loader, PragmaFunction pragma,
                                    vector<FunctionDescription> descriptions = {}) {
    // DuckDB 2.0 reports parameter names from the signature, not from the
    // description, so name the positional arguments there too (no-op before 2.0).
    if (!descriptions.empty() && !descriptions[0].parameter_names.empty()) {
        duckdb_compat::NameParameters(pragma, descriptions[0].parameter_names);
    }
    auto name = pragma.name;
    PragmaFunctionSet set(name);
    set.AddFunction(std::move(pragma));

    CreatePragmaFunctionInfo info(std::move(name), std::move(set));
    info.on_conflict = OnCreateConflict::REPLACE_ON_CONFLICT;
    info.descriptions = std::move(descriptions);

    auto &db = loader.GetDatabaseInstance();
    auto &system_catalog = Catalog::GetSystemCatalog(db);
    auto transaction = CatalogTransaction::GetSystemTransaction(db);
    system_catalog.CreatePragmaFunction(transaction, info);
}

// Builds a FunctionDescription. Descriptions are taken from the function table in
// README.md so the two cannot drift apart silently.
static FunctionDescription TunnelDoc(string description, vector<string> examples,
                                     vector<string> parameter_names = {},
                                     vector<string> categories = {"tunnel"}) {
    FunctionDescription desc;
    desc.description = std::move(description);
    desc.examples = std::move(examples);
    desc.parameter_names = std::move(parameter_names);
    desc.categories = std::move(categories);
    return desc;
}

static void RegisterTunnelFunctions(ExtensionLoader &loader) {
    // Register tunnel secret type
    RegisterTunnelSecretType(loader);

    // Register pragma functions. All arguments here are named parameters except on
    // tunnel_close and tunnel_mesh_activate, so only those two set parameter_names --
    // see the note on RegisterPragmaReplacing.
    RegisterPragmaReplacing(
        loader, CreateTunnelImportPragma(),
        {TunnelDoc("Bring a remote service to a local port; returns (tunnel_id, message). "
                   "Named parameters: secret, remote_host, remote_port, local_port, timeout, bind_all. "
                   "Omitting local_port or passing 0 binds an OS-assigned ephemeral loopback port "
                   "(read back via tunnels().local_port). Binds 127.0.0.1 unless bind_all is true.",
                   {"PRAGMA tunnel_import(secret = 'bastion', remote_host = 'db.internal', "
                    "remote_port = 5432, local_port = 15432);"})});
    RegisterPragmaReplacing(
        loader, CreateTunnelCreatePragma(), // deprecated alias
        {TunnelDoc("Deprecated alias of tunnel_import, kept so existing scripts keep working; "
                   "use tunnel_import instead.",
                   {"PRAGMA tunnel_create(secret = 'bastion', remote_host = 'db.internal', "
                    "remote_port = 5432, local_port = 15432);"})});
    RegisterPragmaReplacing(
        loader, CreateTunnelExportPragma(),
        {TunnelDoc("Publish a local port onto the network; returns (tunnel_id, remote_port, message). "
                   "Named parameters: secret, local_port, local_host, remote_port, remote_host, timeout. "
                   "Over a mesh backend there is no host to name, so remote_host is rejected.",
                   {"PRAGMA tunnel_export(secret = 'ts', local_port = 9494);"})});
    RegisterPragmaReplacing(
        loader, CreateTunnelClosePragma(),
        {TunnelDoc("Close one tunnel by id; idempotent, and reports whether the tunnel was still open.",
                   {"PRAGMA tunnel_close(1);"}, {"tunnel_id"})});
    RegisterPragmaReplacing(
        loader, CreateTunnelCloseAllPragma(),
        {TunnelDoc("Close every open tunnel; idempotent.", {"PRAGMA tunnel_close_all;"})});
#ifdef QUACK_TUNNEL_HAS_MESH
    RegisterPragmaReplacing(
        loader, CreateMeshActivatePragma(),
        {TunnelDoc("Advanced -- force-load a mesh backend ('tailscale' or 'netbird') now. Normally "
                   "automatic on first tunnel_import/tunnel_peers; use only to surface auth errors "
                   "early or to pin the one mesh for this process.",
                   {"PRAGMA tunnel_mesh_activate('tailscale');"}, {"backend"}, {"tunnel", "mesh"})});
#endif

    {
        CreateTableFunctionInfo info(CreateTunnelsTableFunction());
        FunctionDescription desc;
        desc.description = "List all active tunnels (SSH and mesh) with their backend, connection details, status, and healthy flag.";
        desc.examples    = {"SELECT * FROM tunnels()"};
        desc.categories  = {"tunnel"};
        info.descriptions.push_back(std::move(desc));
        // Same reason as RegisterPragmaReplacing: this overload keeps CreateInfo's
        // ERROR_ON_CONFLICT default, so a deprecation stub left by an older erpl would
        // abort the LOAD instead of being replaced.
        info.on_conflict = OnCreateConflict::REPLACE_ON_CONFLICT;
        loader.RegisterFunction(std::move(info));
    }

#ifdef QUACK_TUNNEL_HAS_MESH
    // Mesh discovery (Tailscale/NetBird): peer-local enumeration, no control-plane
    // token. These trigger the lazy mesh-shim dlopen on first use for a given secret.
    // Only present on builds that bundle a mesh backend (glibc Linux + macOS).
    {
        CreateTableFunctionInfo info(CreateTunnelPeersFunction());
        FunctionDescription desc;
        desc.description = "Enumerate mesh peers for a tunnel secret (peer-local, no API token). Optional filters: tag, online_only.";
        desc.examples    = {"SELECT * FROM tunnel_peers(secret = 'ts')",
                            "SELECT * FROM tunnel_peers(secret = 'ts', tag = 'tag:quack-tunnel', online_only = true)"};
        desc.categories  = {"tunnel", "mesh"};
        info.descriptions.push_back(std::move(desc));
        // Same reason as RegisterPragmaReplacing: this overload keeps CreateInfo's
        // ERROR_ON_CONFLICT default, so a deprecation stub left by an older erpl would
        // abort the LOAD instead of being replaced.
        info.on_conflict = OnCreateConflict::REPLACE_ON_CONFLICT;
        loader.RegisterFunction(std::move(info));
    }
    {
        CreateTableFunctionInfo info(CreateTunnelSelfFunction());
        FunctionDescription desc;
        desc.description = "Show this node's own mesh identity (name/ip/tags) for a tunnel secret.";
        desc.examples    = {"SELECT * FROM tunnel_self(secret = 'ts')"};
        desc.categories  = {"tunnel", "mesh"};
        info.descriptions.push_back(std::move(desc));
        // Same reason as RegisterPragmaReplacing: this overload keeps CreateInfo's
        // ERROR_ON_CONFLICT default, so a deprecation stub left by an older erpl would
        // abort the LOAD instead of being replaced.
        info.on_conflict = OnCreateConflict::REPLACE_ON_CONFLICT;
        loader.RegisterFunction(std::move(info));
    }
#endif
}


static void LoadInternal(ExtensionLoader &loader)
{
    // Pin this DSO so DuckDB's dlclose between connections cannot unmap it while
    // the PostHog background telemetry thread is still executing in its pages.
#if defined(__linux__) || defined(__APPLE__)
    {
        static bool pinned = false;
        if (!pinned) {
            Dl_info info;
            if (dladdr((void*)LoadInternal, &info) && info.dli_fname) {
                pinned = (dlopen(info.dli_fname, RTLD_NOW | RTLD_NODELETE) != nullptr);
            }
        }
    }
#endif

    // Suppress OpenSSL's atexit cleanup handler — see erpl_rfc_extension.cpp for full rationale.
#if OPENSSL_VERSION_NUMBER >= 0x10100000L
    OPENSSL_init_ssl(OPENSSL_INIT_NO_ATEXIT, nullptr);
#endif

    loader.SetDescription("Reach any TCP service from DuckDB through an SSH bastion, a Tailscale tailnet, or a NetBird network — one localhost:PORT, no daemon, no root.");

    // Anonymous, opt-out telemetry (SET erpl_telemetry_enabled=false to disable).
    // Standalone: use the shared posthog-telemetry library directly (no erpl_rfc
    // coupling / ../rfc/src/include), matching the erpl_idoc standalone pattern.
    // Before any event: none is sent while enable_external_access is false.
    FollowExternalAccess(loader.GetDatabaseInstance());
    PostHogTelemetry::Instance().SetProduct("quack_tunnel", QUACK_TUNNEL_VERSION, "oss");
    PostHogTelemetry::Instance().AssociateGroup("deployment", PostHogTelemetry::GetDistinctId());
    PostHogTelemetry::Instance().CaptureExtensionLoad("quack_tunnel", QUACK_TUNNEL_VERSION);

    RegisterConfiguration(loader);
    RegisterTunnelFunctions(loader);

    // Last, so a load that fails earlier never advertises itself. Silent unless
    // stderr is a terminal and the ~/.duckdb stamp is over a day old, so piped
    // CLI output, notebooks, CI and the test suite see nothing.
    datazoo::ShowBanner(QUACK_TUNNEL_BANNER);
}

void QuackTunnelExtension::Load(ExtensionLoader &loader) {
    LoadInternal(loader);
}

std::string QuackTunnelExtension::Name() {
    return "quack_tunnel";
}

} // namespace duckdb

extern "C" {
    DUCKDB_CPP_EXTENSION_ENTRY(quack_tunnel, loader) {
        duckdb::LoadInternal(loader);
    }
}

#ifndef DUCKDB_EXTENSION_MAIN
#error DUCKDB_EXTENSION_MAIN not defined
#endif
