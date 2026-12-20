// Standalone unit tests (Catch2) for the verified mesh-shim cache (shim_cache.cpp).
// Real files in a real temp directory, no mocks. Runs on Linux/macOS through the
// POSIX half and on Windows through the Win32 half, which is what production uses
// for <cache>\<hash>\ts_shim.dll. The scenario they guard: someone else can create
// files in the cache directory and plants a same-size DLL there; it must never be
// loaded unverified.
#define CATCH_CONFIG_MAIN
#include "catch.hpp"

#include "shim_cache.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>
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
#include <aclapi.h>
#include <sddl.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;
using namespace quack_tunnel;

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

// --- quack_tunnel_shim_directory value -------------------------------------------

TEST_CASE("the shim directory setting must be empty or an absolute path") {
    CHECK(IsAbsoluteShimDirectory("")); // empty = the platform default
    CHECK_FALSE(IsAbsoluteShimDirectory("shims"));
    CHECK_FALSE(IsAbsoluteShimDirectory("./shims"));
    CHECK_FALSE(IsAbsoluteShimDirectory("../shims"));
    CHECK_FALSE(IsAbsoluteShimDirectory("~/shims"));
#if defined(_WIN32)
    CHECK(IsAbsoluteShimDirectory("C:\\ProgramData\\gw\\shims"));
    CHECK(IsAbsoluteShimDirectory("c:/ProgramData/gw/shims"));
    CHECK(IsAbsoluteShimDirectory("\\\\server\\share\\shims"));
    CHECK_FALSE(IsAbsoluteShimDirectory("C:shims"));     // drive-relative
    CHECK_FALSE(IsAbsoluteShimDirectory("\\shims"));     // relative to the current drive
    CHECK_FALSE(IsAbsoluteShimDirectory("/shims"));      // same
    CHECK_FALSE(IsAbsoluteShimDirectory("C:"));
#else
    CHECK(IsAbsoluteShimDirectory("/var/lib/gw/extensions/tunnel"));
    CHECK(IsAbsoluteShimDirectory("/"));
    CHECK_FALSE(IsAbsoluteShimDirectory("C:\\shims"));
#endif
}

// --- temp names next to the cache file ----------------------------------------

TEST_CASE("pre-created temp names next to the cache file do not stop placement") {
    // Someone who can create files in the directory squats every name of the old,
    // predictable scheme <name>.tmp.<pid>.<counter>. Placement must still succeed.
    TempDir d;
    const auto blob = MakeBlob(4096, 9);
#if defined(_WIN32)
    const std::string pid = std::to_string(GetCurrentProcessId());
#else
    const std::string pid = std::to_string(static_cast<long>(getpid()));
#endif
    for (int i = 0; i < 1000; i++) {
        WriteAll(d.path / (kName + ".tmp." + pid + "." + std::to_string(i)), {0x42});
    }
    auto planted = blob;
    planted[17] ^= 0x01;
    WriteAll(d.path / kName, planted);
    auto f = Place(d, blob);
    CHECK(f.rewritten);
    CHECK(ShimHandleMatchesBlob(f.handle, blob.data(), blob.size()));
    CloseVerifiedShim(f);
    CHECK((ReadAll(d.path / kName) == blob));
    CHECK(Entries(d.path).size() == 1001); // squatters untouched, no temp file of ours left
}

#if !defined(_WIN32)
// --- POSIX: is the configured directory safe to load a library from? -----------

namespace {
bool SafeDirAccepted(const fs::path &p, std::string *message = nullptr) {
    try {
        CheckShimDirectoryIsSafe(p.string());
        return true;
    } catch (const ShimFileError &e) {
        if (message) {
            *message = e.what();
        }
        return false;
    }
}
} // namespace

TEST_CASE("a private shim directory (0700, ours) is accepted") {
    TempDir d;
    REQUIRE(chmod(d.path.string().c_str(), 0700) == 0);
    CHECK(SafeDirAccepted(d.path));
    CHECK(SafeDirAccepted(d.path.string() + "/")); // trailing slash is the same directory
}

TEST_CASE("a group- or world-writable shim directory without the sticky bit is refused, naming it") {
    TempDir d;
    for (mode_t m : {mode_t(0770), mode_t(0777), mode_t(0702)}) {
        REQUIRE(chmod(d.path.string().c_str(), m) == 0);
        std::string msg;
        CHECK_FALSE(SafeDirAccepted(d.path, &msg));
        CHECK_THAT(msg, Catch::Contains(d.path.string()));
        CHECK_THAT(msg, Catch::Contains("writable"));
    }
}

TEST_CASE("a world-writable shim directory with the sticky bit (like /tmp) is accepted") {
    TempDir d;
    REQUIRE(chmod(d.path.string().c_str(), 01777) == 0);
    CHECK(SafeDirAccepted(d.path));
    CHECK(SafeDirAccepted("/tmp"));
}

TEST_CASE("a symlink as the shim directory is refused, not followed") {
    TempDir d;
    fs::create_directory(d.path / "real");
    REQUIRE(chmod((d.path / "real").string().c_str(), 0700) == 0);
    fs::create_directory_symlink(d.path / "real", d.path / "link");
    std::string msg;
    CHECK_FALSE(SafeDirAccepted(d.path / "link", &msg));
    CHECK_THAT(msg, Catch::Contains((d.path / "link").string()));
    CHECK_FALSE(SafeDirAccepted((d.path / "link").string() + "/"));
}

TEST_CASE("a missing shim directory or a file in its place is refused, naming it") {
    TempDir d;
    std::string msg;
    CHECK_FALSE(SafeDirAccepted(d.path / "missing", &msg));
    CHECK_THAT(msg, Catch::Contains((d.path / "missing").string()));
    WriteAll(d.path / "file", {1});
    CHECK_FALSE(SafeDirAccepted(d.path / "file", &msg));
    CHECK_THAT(msg, Catch::Contains((d.path / "file").string()));
}

TEST_CASE("a shim directory owned by another user is refused") {
    // Needs a directory owned by neither us nor root. As non-root we cannot
    // create one, so use an existing one of a system/service user (these exist on
    // practically every distribution and on macOS), otherwise skip.
    if (geteuid() == 0) {
        WARN("running as root: cannot exercise a foreign owner without a second user; skipping");
        return;
    }
    for (const char *parent : {"/var/lib", "/var/cache", "/var/spool", "/var/db", "/var/log", "/home", "/Users"}) {
        std::error_code ec;
        for (fs::directory_iterator it(parent, ec), end; !ec && it != end; it.increment(ec)) {
            struct stat st {};
            const std::string c = it->path().string();
            if (lstat(c.c_str(), &st) == 0 && S_ISDIR(st.st_mode) && st.st_uid != geteuid() && st.st_uid != 0 && access(c.c_str(), R_OK | X_OK) == 0) {
                std::string msg;
                CHECK_FALSE(SafeDirAccepted(c, &msg));
                CHECK_THAT(msg, Catch::Contains("owned by uid"));
                return;
            }
        }
    }
    WARN("no directory owned by another non-root user found; skipping");
}
#endif

#if defined(_WIN32)
// --- Windows: the <hash> directory under a user-supplied root -------------------
namespace {
std::wstring SidString(PSID sid) {
    LPWSTR s = nullptr;
    REQUIRE(ConvertSidToStringSidW(sid, &s));
    std::wstring out(s);
    LocalFree(s);
    return out;
}

std::wstring CurrentUserSid() {
    HANDLE tok = nullptr;
    REQUIRE(OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok));
    DWORD n = 0;
    GetTokenInformation(tok, TokenUser, nullptr, 0, &n);
    std::vector<unsigned char> buf(n);
    REQUIRE(GetTokenInformation(tok, TokenUser, buf.data(), n, &n));
    CloseHandle(tok);
    return SidString(reinterpret_cast<TOKEN_USER *>(buf.data())->User.Sid);
}

// SIDs (as strings) of the allow-ACEs of a directory's DACL, and whether it is protected.
std::vector<std::wstring> DaclSids(const fs::path &dir, bool &is_protected) {
    PACL dacl = nullptr;
    PSECURITY_DESCRIPTOR sd = nullptr;
    REQUIRE(GetNamedSecurityInfoW(dir.wstring().c_str(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr,
                                  nullptr, &dacl, nullptr, &sd) == ERROR_SUCCESS);
    SECURITY_DESCRIPTOR_CONTROL ctl = 0;
    DWORD rev = 0;
    REQUIRE(GetSecurityDescriptorControl(sd, &ctl, &rev));
    is_protected = (ctl & SE_DACL_PROTECTED) != 0;
    std::vector<std::wstring> sids;
    for (DWORD i = 0; dacl != nullptr && i < dacl->AceCount; i++) {
        void *ace = nullptr;
        REQUIRE(GetAce(dacl, i, &ace));
        auto *hdr = static_cast<ACE_HEADER *>(ace);
        REQUIRE(hdr->AceType == ACCESS_ALLOWED_ACE_TYPE);
        sids.push_back(SidString(&static_cast<ACCESS_ALLOWED_ACE *>(ace)->SidStart));
    }
    LocalFree(sd);
    return sids;
}
} // namespace

TEST_CASE("the shim hash directory gets a protected owner/SYSTEM/Administrators DACL") {
    TempDir d;
    const std::string sub = MakePrivateShimSubdirectory(d.path.string(), "0123456789abcdef");
    CHECK(sub == (d.path / "0123456789abcdef").string());
    bool prot = false;
    auto sids = DaclSids(sub, prot);
    CHECK(prot); // nothing inherited from the (possibly shared) root
    std::sort(sids.begin(), sids.end());
    sids.erase(std::unique(sids.begin(), sids.end()), sids.end());
    std::vector<std::wstring> want {CurrentUserSid(), L"S-1-5-18", L"S-1-5-32-544"};
    std::sort(want.begin(), want.end());
    want.erase(std::unique(want.begin(), want.end()), want.end());
    CHECK((sids == want));

    // The cache file placed inside inherits that DACL.
    const auto blob = MakeBlob(4096, 10);
    auto f = PlaceVerifiedShim(sub, kName, blob.data(), blob.size());
    CloseVerifiedShim(f);
    bool fprot = true;
    auto fsids = DaclSids(fs::path(sub) / kName, fprot);
    std::sort(fsids.begin(), fsids.end());
    fsids.erase(std::unique(fsids.begin(), fsids.end()), fsids.end());
    CHECK((fsids == want));
}

TEST_CASE("an existing hash directory of ours with an inherited DACL is locked down") {
    TempDir d;
    fs::create_directory(d.path / "feedfacefeedface"); // as an older version left it
    bool prot = true;
    DaclSids(d.path / "feedfacefeedface", prot);
    REQUIRE_FALSE(prot);
    MakePrivateShimSubdirectory(d.path.string(), "feedfacefeedface");
    DaclSids(d.path / "feedfacefeedface", prot);
    CHECK(prot);
}

TEST_CASE("a reparse point in place of the hash directory is refused") {
    TempDir d;
    fs::create_directory(d.path / "target");
    // A junction needs no privilege (a directory symlink would).
    const std::string cmd = "cmd /c mklink /J \"" + (d.path / "aaaaaaaaaaaaaaaa").string() + "\" \"" +
                            (d.path / "target").string() + "\" >nul";
    REQUIRE(std::system(cmd.c_str()) == 0);
    REQUIRE(fs::exists(d.path / "aaaaaaaaaaaaaaaa"));
    bool threw = false;
    try {
        MakePrivateShimSubdirectory(d.path.string(), "aaaaaaaaaaaaaaaa");
    } catch (const ShimFileError &e) {
        threw = true;
        CHECK_THAT(e.what(), Catch::Contains("aaaaaaaaaaaaaaaa"));
    }
    CHECK(threw);
}
#endif
