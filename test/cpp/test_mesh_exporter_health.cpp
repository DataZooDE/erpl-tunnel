// Standalone unit tests (Catch2) for MeshExporter::IsHealthy().
//
// Compile & run (needs DuckDB headers, Catch2, yyjson, and libssh2 headers):
//   g++ -std=c++17 -O0 -g -ffunction-sections -fdata-sections -Wl,--gc-sections \
//       -DQUACK_TUNNEL_HAS_MESH \
//       -Iduckdb/src/include -Isrc/include \
//       -Iduckdb/third_party/yyjson/include -Iduckdb/third_party/catch \
//       test/cpp/test_mesh_exporter_health.cpp \
//       src/mesh_exporter.cpp src/mesh_peers_json.cpp \
//       duckdb/third_party/yyjson/yyjson.cpp \
//       -o build/test_mesh_exporter_health
//   build/test_mesh_exporter_health
#define CATCH_CONFIG_MAIN
#include "catch.hpp"

#include "mesh_exporter.hpp"

#include <atomic>
#include <functional>
#include <memory>
#include <string>

namespace duckdb {

// Minimal definitions for the non-virtual MeshBackend symbols referenced when
// linking without src/mesh_backend.cpp (which pulls in DuckDB and MeshLoader).
MeshBackend::MeshBackend(MeshOptions opts) : opts_(std::move(opts)) {}
MeshBackend::~MeshBackend() = default;
void MeshBackend::EnsureUp() {}
long MeshBackend::Export(int, const std::string &, int) { return 0; }
void MeshBackend::Unexport(long) noexcept {}
std::string MeshBackend::SelfJson() { return "{}"; }
bool MeshBackend::IsOnline() { return false; }

namespace {

class FakeMeshBackend : public MeshBackend {
public:
    explicit FakeMeshBackend(MeshKind kind = MeshKind::NetBird)
        : MeshBackend([kind]() {
              MeshOptions opts;
              opts.kind = kind;
              return opts;
          }()) {}

    void EnsureUp() override {}

    long Export(int, const std::string &, int) override { return 42; }

    void Unexport(long handle) noexcept override {
        unexport_calls.fetch_add(1);
        last_unexported_handle.store(handle);
    }

    std::string SelfJson() override {
        return online.load()
                   ? R"({"backend":"netbird","host_name":"n","dns_name":"n.nb","mesh_ip":"100.64.0.1","tags":[],"online":true})"
                   : R"({"backend":"netbird","host_name":"n","dns_name":"n.nb","mesh_ip":"100.64.0.1","tags":[],"online":false})";
    }

    bool IsOnline() override {
        is_online_calls.fetch_add(1);
        if (on_is_online) {
            on_is_online();
        }
        return online.load();
    }

    std::atomic<bool> online{true};
    std::atomic<int> is_online_calls{0};
    std::atomic<int> unexport_calls{0};
    std::atomic<long> last_unexported_handle{0};
    std::function<void()> on_is_online;
};

} // namespace

TEST_CASE("MeshExporter::IsHealthy tracks backend online state while keeping IsActive listening") {
    auto backend = std::make_shared<FakeMeshBackend>(MeshKind::NetBird);
    MeshExporter exporter(backend, 9999, "127.0.0.1", 8080);

    SECTION("before Start, neither active nor healthy, and backend is not queried") {
        CHECK_FALSE(exporter.IsActive());
        CHECK_FALSE(exporter.IsHealthy());
        CHECK(backend->is_online_calls.load() == 0);
    }

    exporter.Start();

    SECTION("online=true yields IsActive()==true and IsHealthy()==true") {
        backend->online.store(true);
        CHECK(exporter.IsActive());
        CHECK(exporter.IsHealthy());
        CHECK(exporter.GetAttributes().remote_host == "100.64.0.1");
        CHECK(backend->is_online_calls.load() == 1);
    }

    SECTION("online=false yields IsHealthy()==false while IsActive() remains true") {
        backend->online.store(false);
        CHECK(exporter.IsActive());
        CHECK_FALSE(exporter.IsHealthy());
        CHECK(backend->is_online_calls.load() == 1);
    }

    SECTION("IsHealthy queries backend outside mu_ so GetAttributes cannot deadlock") {
        bool attrs_read = false;
        backend->on_is_online = [&]() {
            auto attrs = exporter.GetAttributes();
            attrs_read = (attrs.direction == "export" && attrs.remote_port == 9999);
        };
        CHECK(exporter.IsHealthy());
        CHECK(attrs_read);
    }

    SECTION("after Close, neither active nor healthy, and backend is not queried") {
        exporter.Close();
        CHECK(backend->unexport_calls.load() == 1);
        CHECK(backend->last_unexported_handle.load() == 42);
        backend->is_online_calls.store(0);
        CHECK_FALSE(exporter.IsActive());
        CHECK_FALSE(exporter.IsHealthy());
        CHECK(backend->is_online_calls.load() == 0);
    }
}

} // namespace duckdb
