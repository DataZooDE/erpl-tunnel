// Standalone unit tests (Catch2) for the verified mesh-shim cache (shim_cache.cpp).
// Real files in a real temp directory, no mocks. Runs on Linux/macOS through the
// POSIX half and on Windows through the Win32 half, which is what production uses
// for <cache>\<hash>\ts_shim.dll. The scenario they guard: someone else can create
// files in the cache directory and plants a same-size DLL there; it must never be
// loaded unverified.
#define CATCH_CONFIG_MAIN
#include "catch.hpp"

#include "shim_cache.hpp"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <random>
#include <string>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;
using namespace erpl_tunnel;

namespace {

// A blob larger than one read chunk (1 MiB), so chunked comparison is exercised.
std::vector<unsigned char> MakeBlob(size_t n, unsigned seed) {
    std::vector<unsigned char> b(n);
    std::mt19937 rng(seed);
    for (auto &c : b) {
        c = static_cast<unsigned char>(rng());
    }
    return b;
}

// Compare with CHECK((ReadAll(p) == blob)): the extra parentheses stop Catch from
// printing megabytes of bytes on failure.
std::vector<unsigned char> ReadAll(const fs::path &p) {
    std::ifstream in(p, std::ios::binary);
    return std::vector<unsigned char>(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

void WriteAll(const fs::path &p, const std::vector<unsigned char> &b) {
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char *>(b.data()), static_cast<std::streamsize>(b.size()));
}

std::vector<std::string> Entries(const fs::path &dir) {
    std::vector<std::string> names;
    for (auto &e : fs::directory_iterator(dir)) {
        names.push_back(e.path().filename().string());
    }
    return names;
}

struct TempDir {
    fs::path path;
    TempDir() {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path = fs::temp_directory_path() / ("erpl_shim_cache_test_" + std::to_string(stamp));
        fs::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
#if !defined(_WIN32)
        chmod(path.string().c_str(), 0700);
#endif
        fs::remove_all(path, ec);
    }
};

const std::string kName = "ts_shim.dll";

VerifiedShimFile Place(const TempDir &d, const std::vector<unsigned char> &blob) {
    return PlaceVerifiedShim(d.path.string(), kName, blob.data(), blob.size());
}

} // namespace

TEST_CASE("missing cache file is written and verified") {
    TempDir d;
    const auto blob = MakeBlob(3 * 1024 * 1024 + 17, 1);
    auto f = Place(d, blob);
    CHECK(f.rewritten);
    CHECK(f.path == (d.path / kName).string());
    CHECK(ShimHandleMatchesBlob(f.handle, blob.data(), blob.size()));
    CloseVerifiedShim(f);
    CHECK((ReadAll(d.path / kName) == blob));
    CHECK(Entries(d.path) == std::vector<std::string> {kName}); // no temp file left
}

TEST_CASE("a matching cache file is reused, not rewritten") {
    TempDir d;
    const auto blob = MakeBlob(200000, 2);
    WriteAll(d.path / kName, blob);
    auto f = Place(d, blob);
    CHECK_FALSE(f.rewritten);
    CloseVerifiedShim(f);
    CHECK((ReadAll(d.path / kName) == blob));
}

TEST_CASE("a planted same-size file with different bytes is replaced, never reused") {
    TempDir d;
    const auto blob = MakeBlob(2 * 1024 * 1024 + 5, 3);
    auto planted = blob;
    planted[planted.size() / 2] ^= 0xFF; // same size, one byte differs (past the first chunk)
    WriteAll(d.path / kName, planted);

    auto f = Place(d, blob);
    CHECK(f.rewritten);
    CHECK(ShimHandleMatchesBlob(f.handle, blob.data(), blob.size()));
    CloseVerifiedShim(f);
    CHECK((ReadAll(d.path / kName) == blob));
    CHECK(Entries(d.path) == std::vector<std::string> {kName});
}

TEST_CASE("a planted file that only starts with the blob is replaced") {
    TempDir d;
    const auto blob = MakeBlob(4096, 4);
    auto planted = blob;
    planted.push_back(0x90);
    WriteAll(d.path / kName, planted);
    auto f = Place(d, blob);
    CHECK(f.rewritten);
    CloseVerifiedShim(f);
    CHECK((ReadAll(d.path / kName) == blob));
}

TEST_CASE("a planted directory in place of the cache file is refused, naming the file") {
    TempDir d;
    const auto blob = MakeBlob(4096, 5);
    fs::create_directory(d.path / kName);
    fs::create_directory(d.path / kName / "child"); // non-empty: rename cannot replace it
    try {
        auto f = Place(d, blob);
        CloseVerifiedShim(f);
        FAIL("expected ShimFileError");
    } catch (const ShimFileError &e) {
        CHECK_THAT(e.what(), Catch::Contains((d.path / kName).string()));
    }
}

TEST_CASE("a planted wrong file that cannot be replaced fails activation, naming the file") {
    TempDir d;
    const auto blob = MakeBlob(65536, 6);
    auto planted = blob;
    planted[0] ^= 0x01;
    WriteAll(d.path / kName, planted);

#if defined(_WIN32)
    // Another process holds the planted file open exclusively: it cannot be
    // verified, renamed over or deleted.
    HANDLE lock = CreateFileW((d.path / kName).wstring().c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    REQUIRE(lock != INVALID_HANDLE_VALUE);
#else
    if (geteuid() == 0) {
        WARN("running as root: a read-only directory does not stop root; skipping");
        return;
    }
    REQUIRE(chmod(d.path.string().c_str(), 0500) == 0); // read-only directory
#endif

    bool threw = false;
    try {
        auto f = Place(d, blob);
        CloseVerifiedShim(f);
    } catch (const ShimFileError &e) {
        threw = true;
        CHECK_THAT(e.what(), Catch::Contains((d.path / kName).string()));
    }
#if defined(_WIN32)
    CloseHandle(lock);
#else
    chmod(d.path.string().c_str(), 0700);
#endif
    CHECK(threw);
    CHECK((ReadAll(d.path / kName) == planted)); // untouched, and not handed out
    CHECK(Entries(d.path) == std::vector<std::string> {kName});
}

#if !defined(_WIN32)
TEST_CASE("a planted symlink is replaced by a regular file, not followed") {
    TempDir d;
    const auto blob = MakeBlob(4096, 7);
    // The link even points at a correct copy: following it would load a file the
    // attacker controls and can change after verification.
    WriteAll(d.path / "elsewhere.dll", blob);
    fs::create_symlink(d.path / "elsewhere.dll", d.path / kName);
    auto f = Place(d, blob);
    CHECK(f.rewritten);
    CloseVerifiedShim(f);
    CHECK_FALSE(fs::is_symlink(d.path / kName));
    CHECK((ReadAll(d.path / kName) == blob));
}
#endif

TEST_CASE("ShimHandleMatchesBlob compares bytes, not just the size") {
    TempDir d;
    const auto blob = MakeBlob(1000, 8);
    auto other = blob;
    other[999] ^= 0x80;
    WriteAll(d.path / kName, other);
    auto f = Place(d, other); // place `other`, then ask whether it matches `blob`
    CHECK_FALSE(ShimHandleMatchesBlob(f.handle, blob.data(), blob.size()));
    CHECK(ShimHandleMatchesBlob(f.handle, other.data(), other.size()));
    CloseVerifiedShim(f);
}
