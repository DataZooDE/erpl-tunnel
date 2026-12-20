#include "mesh_loader.hpp"
#include "shim_cache.hpp"

#include "duckdb/common/exception.hpp"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <shlobj.h>
#else
#include <dlfcn.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace duckdb {

namespace {

#if defined(_WIN32)

// Human-readable text for a GetLastError() code, so load failures say what went
// wrong instead of just a number.
std::string Win32ErrorMessage(DWORD code) {
    LPWSTR buf = nullptr;
    const DWORD n = FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_ALLOCATE_BUFFER |
                                       FORMAT_MESSAGE_IGNORE_INSERTS,
                                   nullptr, code, 0, reinterpret_cast<LPWSTR>(&buf), 0, nullptr);
    std::string out;
    if (n != 0 && buf != nullptr) {
        const int need = WideCharToMultiByte(CP_UTF8, 0, buf, static_cast<int>(n), nullptr, 0, nullptr, nullptr);
        if (need > 0) {
            out.resize(static_cast<size_t>(need));
            WideCharToMultiByte(CP_UTF8, 0, buf, static_cast<int>(n), out.data(), need, nullptr, nullptr);
        }
    }
    if (buf != nullptr) {
        LocalFree(buf);
    }
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) {
        out.pop_back();
    }
    return out.empty() ? ("error " + std::to_string(code)) : out;
}

std::wstring FromUtf8(const std::string &s) {
    if (s.empty()) {
        return {};
    }
    const int need = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring out(static_cast<size_t>(need > 0 ? need : 0), L'\0');
    if (need > 0) {
        MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), out.data(), need);
    }
    return out;
}

std::string ToUtf8(const std::wstring &w) {
    if (w.empty()) {
        return {};
    }
    const int need = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<size_t>(need > 0 ? need : 0), '\0');
    if (need > 0) {
        WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), out.data(), need, nullptr, nullptr);
    }
    return out;
}

// FNV-1a over the blob. This is only a cache key that makes the path
// self-invalidating across extension versions — NOT an integrity check. The cache
// directory may be writable by others, so the cached file's bytes are always
// compared with the embedded blob before loading (shim_cache.cpp).
std::wstring BlobHashHex(const unsigned char *blob, uint64_t len) {
    uint64_t h = 1469598103934665603ULL;
    for (uint64_t i = 0; i < len; i++) {
        h ^= blob[i];
        h *= 1099511628211ULL;
    }
    wchar_t buf[17];
    swprintf(buf, 17, L"%016llx", static_cast<unsigned long long>(h));
    return std::wstring(buf);
}

// %LOCALAPPDATA%\DataZoo\quack-tunnel\shims — a normal per-user application cache.
// Deliberately NOT %TEMP%: a loaded DLL cannot be deleted on Windows, so the Unix
// "unlink straight after load" trick is impossible and temp copies would pile up;
// and "write an executable to %TEMP% then immediately load it" is the canonical
// dropper signature that endpoint-protection rules block. %LOCALAPPDATA% is also
// already ACL'd to this user, which is what NFR-5 wants.
std::wstring ShimCacheRoot() {
    PWSTR p = nullptr;
    std::wstring root;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_CREATE, nullptr, &p)) && p != nullptr) {
        root = p;
    }
    if (p != nullptr) {
        CoTaskMemFree(p);
    }
    if (root.empty()) {
        wchar_t tmp[MAX_PATH + 1];
        const DWORD n = GetTempPathW(MAX_PATH + 1, tmp);
        if (n == 0) {
            throw IOException("Tunnel: could not determine a directory for the mesh shim cache.");
        }
        root.assign(tmp, n);
        if (!root.empty() && root.back() == L'\\') {
            root.pop_back();
        }
    }
    return root + L"\\DataZoo\\quack-tunnel\\shims";
}

void CreateDirectoryTree(const std::wstring &path) {
    for (size_t i = 0; i <= path.size(); i++) {
        if (i == path.size() || path[i] == L'\\') {
            if (i < 3) {
                continue; // skip the drive root, e.g. "C:\"
            }
            const std::wstring part = path.substr(0, i);
            if (!CreateDirectoryW(part.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) {
                throw IOException("Tunnel: could not create the mesh shim cache directory '" +
                                  ToUtf8(part) + "': " + Win32ErrorMessage(GetLastError()));
            }
        }
    }
}

#endif // _WIN32

} // namespace

// Embedded shim blobs — provided by generated sources (scripts/embed_blob.cmake),
// linked in only for the mesh backends this build bundles (MESH_BACKEND flag).
#ifdef MESH_HAVE_TAILSCALE
extern "C" const unsigned char ts_shim_blob[];
extern "C" const uint64_t ts_shim_blob_len;
#endif
#ifdef MESH_HAVE_NETBIRD
extern "C" const unsigned char nb_shim_blob[];
extern "C" const uint64_t nb_shim_blob_len;
#endif

std::mutex MeshLoader::mutex_;
MeshKind MeshLoader::active_kind_ = MeshKind::None;
MeshApi MeshLoader::api_ = {};
void *MeshLoader::handle_ = nullptr;
std::string MeshLoader::extracted_path_;

const char *MeshKindName(MeshKind kind) {
    switch (kind) {
    case MeshKind::Tailscale:
        return "Tailscale";
    case MeshKind::NetBird:
        return "NetBird";
    default:
        return "none";
    }
}

bool MeshLoader::IsCompiledIn(MeshKind kind) {
    switch (kind) {
    case MeshKind::Tailscale:
#ifdef MESH_HAVE_TAILSCALE
        return true;
#else
        return false;
#endif
    case MeshKind::NetBird:
#ifdef MESH_HAVE_NETBIRD
        return true;
#else
        return false;
#endif
    default:
        return false;
    }
}

MeshKind MeshLoader::ActiveKind() {
    std::lock_guard<std::mutex> lock(mutex_);
    return active_kind_;
}

static void GetBlob(MeshKind kind, const unsigned char *&data, uint64_t &len) {
    data = nullptr;
    len = 0;
#ifdef MESH_HAVE_TAILSCALE
    if (kind == MeshKind::Tailscale) {
        data = ts_shim_blob;
        len = ts_shim_blob_len;
        return;
    }
#endif
#ifdef MESH_HAVE_NETBIRD
    if (kind == MeshKind::NetBird) {
        data = nb_shim_blob;
        len = nb_shim_blob_len;
        return;
    }
#endif
    (void)kind;
}

namespace {

#if defined(_WIN32)
using NativePath = std::wstring;
#else
using NativePath = std::string;
#endif

#if !defined(_WIN32)
// Same file (device + inode) as the open descriptor?
bool SameFile(const struct stat &a, int fd) {
    struct stat b {};
    return fstat(fd, &b) == 0 && a.st_dev == b.st_dev && a.st_ino == b.st_ino;
}
#endif

// A shim file ready to load. Its bytes were compared with the embedded blob and it
// is still open, so what gets loaded is the file that was verified (see LoadShim).
// Owns that handle: whichever way activation ends (loaded, a load error, a missing
// symbol, a kind mismatch), the destructor closes it and, on Unix, unlinks the
// extracted file if the path still names it. Windows keeps the cache file.
struct PlacedShim {
    NativePath path;
#if defined(_WIN32)
    quack_tunnel::VerifiedShimFile file; // open without write/delete sharing
#else
    int fd = -1; // the descriptor the bytes were written and verified through
#endif

    PlacedShim() = default;
    PlacedShim(const PlacedShim &) = delete;
    PlacedShim &operator=(const PlacedShim &) = delete;
    PlacedShim(PlacedShim &&other) noexcept : path(std::move(other.path)) {
#if defined(_WIN32)
        file = std::move(other.file);
        other.file.handle = INVALID_HANDLE_VALUE;
#else
        fd = other.fd;
        other.fd = -1;
#endif
    }
    PlacedShim &operator=(PlacedShim &&) = delete;
    ~PlacedShim() { Release(); }

    void Release() noexcept {
#if defined(_WIN32)
        quack_tunnel::CloseVerifiedShim(file);
#else
        if (fd < 0) {
            return;
        }
        // Unlink the extracted path, but only if it still names our file.
        struct stat st {};
        if (lstat(path.c_str(), &st) == 0 && SameFile(st, fd)) {
            ::remove(path.c_str());
        }
        close(fd);
        fd = -1;
#endif
    }
};

// Put the embedded blob somewhere the OS loader can load it from. Unix uses a
// private temp file that is unlinked right after loading; Windows uses a
// content-addressed per-user cache (see ShimCacheRoot) whose file is verified
// byte for byte and replaced if it differs. `shim_dir` (setting
// quack_tunnel_shim_directory) replaces /tmp resp. the cache root when non-empty;
// it must already exist.
PlacedShim ExtractShim(MeshKind kind, const unsigned char *blob, uint64_t len, const std::string &shim_dir) {
    PlacedShim placed;
#if defined(_WIN32)
    std::wstring dir;
    if (shim_dir.empty()) {
        dir = ShimCacheRoot() + L"\\" + BlobHashHex(blob, len);
        CreateDirectoryTree(dir);
    } else {
        std::wstring root = FromUtf8(shim_dir);
        for (auto &c : root) {
            if (c == L'/') {
                c = L'\\';
            }
        }
        while (root.size() > 3 && root.back() == L'\\') {
            root.pop_back();
        }
        const DWORD attrs = GetFileAttributesW(root.c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES || !(attrs & FILE_ATTRIBUTE_DIRECTORY)) {
            const DWORD e = attrs == INVALID_FILE_ATTRIBUTES ? GetLastError() : ERROR_DIRECTORY;
            throw IOException("Tunnel: could not use the mesh shim directory '" + shim_dir +
                              "': " + Win32ErrorMessage(e));
        }
        // The root may be shared (ProgramData, say): the <hash> directory below it
        // is made private to this user, SYSTEM and Administrators, so nobody else
        // can plant files that we would then have to fail on.
        try {
            dir = FromUtf8(quack_tunnel::MakePrivateShimSubdirectory(ToUtf8(root), ToUtf8(BlobHashHex(blob, len))));
        } catch (const quack_tunnel::ShimFileError &e) {
            throw IOException(e.what());
        }
    }
    // Never trust what is already there: the directory may have been created, or
    // be writable, by another local user. PlaceVerifiedShim reuses the file only if
    // its bytes equal the blob, otherwise replaces it atomically (temp file in the
    // same directory, verified, renamed over), and fails naming the file if it
    // cannot. Another process having a correct copy loaded is fine.
    try {
        placed.file = quack_tunnel::PlaceVerifiedShim(ToUtf8(dir), kind == MeshKind::Tailscale ? "ts_shim.dll" : "nb_shim.dll",
                                                     blob, len);
    } catch (const quack_tunnel::ShimFileError &e) {
        throw IOException(e.what());
    }
    placed.path = FromUtf8(placed.file.path);
    return placed;
#else
    // A configured directory is where the library is loaded from (macOS: by path),
    // so nobody else may be able to swap files in it. /tmp is sticky.
    if (!shim_dir.empty()) {
        try {
            quack_tunnel::CheckShimDirectoryIsSafe(shim_dir);
        } catch (const quack_tunnel::ShimFileError &e) {
            throw IOException(e.what());
        }
    }
    std::string dir = shim_dir.empty() ? std::string("/tmp") : shim_dir;
    while (dir.size() > 1 && dir.back() == '/') {
        dir.pop_back();
    }
    const std::string pattern = (dir == "/" ? std::string() : dir) + "/quack_tunnel_meshXXXXXX";
    std::vector<char> tmpl(pattern.begin(), pattern.end());
    tmpl.push_back('\0');
    // O_CLOEXEC atomically: a concurrent fork+exec must not inherit a writable
    // descriptor to the not-yet-verified shim.
    int fd = mkostemp(tmpl.data(), O_CLOEXEC);
    if (fd < 0) {
        const int e = errno;
        throw IOException("Tunnel: could not create temp file for the mesh shim in '" + dir +
                          "': " + std::strerror(e));
    }
    placed.path = tmpl.data();
    placed.fd = fd; // from here on the destructor unlinks and closes it on any error
    // Restrictive perms: only this user may read/execute the extracted library (NFR-5).
    fchmod(fd, 0700);
    uint64_t written = 0;
    while (written < len) {
        const ssize_t n = ::write(fd, blob + written, static_cast<size_t>(len - written));
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            const int e = n < 0 ? errno : EIO;
            throw IOException("Tunnel: could not write the mesh shim to '" + placed.path + "': " + std::strerror(e));
        }
        written += static_cast<uint64_t>(n);
    }
    // Read it back through the same descriptor: what is on disk is the embedded shim.
    if (!quack_tunnel::ShimHandleMatchesBlob(fd, blob, len)) {
        throw IOException("Tunnel: the mesh shim written to '" + placed.path +
                          "' does not read back as the embedded shim; refusing to load it.");
    }
    (void)kind;
    return placed;
#endif
}

void *LoadShim(PlacedShim &placed, MeshKind kind) {
#if defined(_WIN32)
    // Load the file we hold open and verified, by its final path (reparse points
    // resolved): while our handle denies write/delete sharing, neither the file nor
    // a directory on that path can be changed, renamed or replaced.
    std::wstring load_path = placed.path;
    {
        std::vector<wchar_t> buf(1024);
        DWORD n = GetFinalPathNameByHandleW(placed.file.handle, buf.data(), static_cast<DWORD>(buf.size()),
                                            FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
        if (n >= buf.size()) {
            buf.resize(n + 1);
            n = GetFinalPathNameByHandleW(placed.file.handle, buf.data(), static_cast<DWORD>(buf.size()),
                                          FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
        }
        if (n == 0 || n >= buf.size()) {
            const DWORD e = GetLastError();
            throw IOException("Tunnel: could not resolve the mesh shim path '" + ToUtf8(placed.path) +
                              "': " + Win32ErrorMessage(e));
        }
        load_path.assign(buf.data(), n);
        // "\\?\C:\..." -> "C:\..." (the loader takes either; keep messages familiar).
        if (load_path.rfind(L"\\\\?\\", 0) == 0 && load_path.size() > 6 && load_path[5] == L':' &&
            load_path.size() < MAX_PATH + 4) {
            load_path = load_path.substr(4);
        }
    }
    // Dependencies come from System32 only, never from the shim's (possibly
    // shared-writable) directory: the shim must depend only on system DLLs.
    HMODULE h = LoadLibraryExW(load_path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    const DWORD e = h == nullptr ? GetLastError() : 0;
    quack_tunnel::CloseVerifiedShim(placed.file);
    if (h == nullptr) {
        std::string hint;
        if (e == ERROR_MOD_NOT_FOUND) {
            hint = " (a dependent DLL is missing — the shim must depend only on system DLLs; "
                   "rebuild it with -static-libgcc)";
        }
        throw IOException("Tunnel: failed to load the " + std::string(MeshKindName(kind)) +
                          " shim from '" + ToUtf8(load_path) + "': " + Win32ErrorMessage(e) + hint);
    }
    return reinterpret_cast<void *>(h);
#else
    // Load the very inode that was written and verified. On Linux, go through the
    // descriptor (/proc/self/fd/N), so swapping the path afterwards changes nothing.
    // Elsewhere (macOS, or no /proc) the path must still name that inode; the gap
    // between this check and dlopen is the residual window.
    std::string load_name;
#if defined(__linux__)
    {
        const std::string via_fd = "/proc/self/fd/" + std::to_string(placed.fd);
        struct stat st {};
        if (stat(via_fd.c_str(), &st) == 0 && SameFile(st, placed.fd)) {
            // dlopen matches already-loaded objects by name: never reuse a name
            // some other component may already have loaded.
            void *already = dlopen(via_fd.c_str(), RTLD_NOW | RTLD_NOLOAD);
            if (already == nullptr) {
                load_name = via_fd;
            } else {
                dlclose(already);
            }
        }
    }
#endif
    if (load_name.empty()) {
        struct stat st {};
        if (lstat(placed.path.c_str(), &st) != 0 || !S_ISREG(st.st_mode) || !SameFile(st, placed.fd)) {
            throw IOException("Tunnel: the extracted " + std::string(MeshKindName(kind)) + " shim '" +
                              placed.path + "' was replaced before it could be loaded; refusing to load it.");
        }
        load_name = placed.path;
    }
    void *h = dlopen(load_name.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (h == nullptr) {
        // Note: dlerror() clears the error, so it must be read exactly once.
        const char *derr = dlerror();
        std::string err = derr ? derr : "unknown";
        throw IOException("Tunnel: failed to load the " + std::string(MeshKindName(kind)) +
                          " shim from '" + placed.path + "': " + err);
    }
    return h;
#endif
}

void *ResolveSymbol(void *handle, const char *name) {
#if defined(_WIN32)
    void *sym = reinterpret_cast<void *>(GetProcAddress(reinterpret_cast<HMODULE>(handle), name));
#else
    void *sym = dlsym(handle, name);
#endif
    if (sym == nullptr) {
        // Deliberately no dlclose/FreeLibrary: by this point the shim's Go runtime
        // has started threads, and unmapping it would leave them running in freed
        // pages. A Go c-shared library is loaded for the life of the process.
        throw IOException("Tunnel: mesh shim is missing symbol '" + std::string(name) + "'.");
    }
    return sym;
}

} // namespace

const MeshApi &MeshLoader::Activate(MeshKind kind, const std::string &shim_directory) {
#if !defined(__linux__) && !defined(__APPLE__) && !defined(_WIN32)
    throw NotImplementedException("Tunnel: mesh backends are not supported on this platform.");
#else
    std::lock_guard<std::mutex> lock(mutex_);

    // Build-time bundle check (FR-27): fail with an install hint, not a dlsym error.
    if (!IsCompiledIn(kind)) {
        throw InvalidInputException(
            std::string("Tunnel: this build does not include the ") + MeshKindName(kind) +
            " backend. Install the quack_tunnel build with MESH_BACKEND=" +
            (kind == MeshKind::Tailscale ? "tailscale" : "netbird") + " (or 'both').");
    }

    // Single-mesh latch (ADR-011): first mesh activated wins.
    if (active_kind_ != MeshKind::None) {
        if (active_kind_ == kind) {
            return api_; // same mesh, already loaded — idempotent
        }
        throw InvalidInputException(
            std::string("Tunnel: ") + MeshKindName(active_kind_) +
            " is active in this DuckDB process; " + MeshKindName(kind) +
            " cannot be loaded — start a new session for a different mesh.");
    }

    // First activation: extract the embedded blob (in quack_tunnel_shim_directory
    // if set), verify the file's bytes against it, and load exactly that file.
    // The SET callback already refuses relative paths; this also covers a value
    // that reached the setting some other way.
    if (!quack_tunnel::IsAbsoluteShimDirectory(shim_directory)) {
        throw InvalidInputException("Tunnel: quack_tunnel_shim_directory must be an absolute path (got '" +
                                    shim_directory + "').");
    }
    const unsigned char *blob = nullptr;
    uint64_t blob_len = 0;
    GetBlob(kind, blob, blob_len);
    if (blob == nullptr || blob_len == 0) {
        throw InternalException("Tunnel: mesh shim blob missing for " + std::string(MeshKindName(kind)));
    }

    PlacedShim placed = ExtractShim(kind, blob, blob_len, shim_directory);
    void *h = LoadShim(placed, kind);

    // Resolve the C ABI (mesh_shim.h). Any missing symbol is a build error.
    MeshApi api{};
    auto resolve = [&](const char *name) -> void * { return ResolveSymbol(h, name); };
    api.kind = reinterpret_cast<int (*)()>(resolve("mesh_kind"));
    api.node_new = reinterpret_cast<long (*)()>(resolve("mesh_new"));
    api.set_str = reinterpret_cast<int (*)(long, const char *, const char *)>(resolve("mesh_set_str"));
    api.set_bool = reinterpret_cast<int (*)(long, const char *, int)>(resolve("mesh_set_bool"));
    api.up = reinterpret_cast<int (*)(long)>(resolve("mesh_up"));
    api.dial = reinterpret_cast<int (*)(long, const char *, int, MeshStream *)>(resolve("mesh_dial"));
    api.mesh_export = reinterpret_cast<int (*)(long, int, const char *, int, long *)>(resolve("mesh_export"));
    api.mesh_unexport = reinterpret_cast<int (*)(long, long)>(resolve("mesh_unexport"));
    api.peers_json = reinterpret_cast<int (*)(long, char *, size_t, size_t *)>(resolve("mesh_peers_json"));
    api.self_json = reinterpret_cast<int (*)(long, char *, size_t, size_t *)>(resolve("mesh_self_json"));
    api.errmsg = reinterpret_cast<int (*)(long, char *, size_t)>(resolve("mesh_errmsg"));
    api.close = reinterpret_cast<int (*)(long)>(resolve("mesh_close"));

    // Sanity: the shim's self-reported kind must match what we asked for.
    const int reported = api.kind();
    if (reported != static_cast<int>(kind)) {
        // No unload here either — the shim's Go runtime is already up (see ResolveSymbol).
        throw InternalException("Tunnel: mesh shim kind mismatch (asked " +
                                std::to_string(static_cast<int>(kind)) + ", shim reports " +
                                std::to_string(reported) + ").");
    }

    handle_ = h;
    api_ = api;
#if defined(_WIN32)
    extracted_path_ = ToUtf8(placed.path);
#else
    extracted_path_ = placed.path;
#endif
    active_kind_ = kind;
    // Unix unlinks the extracted file now that it is mapped; Windows keeps the
    // cache entry (a loaded DLL cannot be deleted, and it is reused next time).
    placed.Release();
    return api_;
#endif
}

} // namespace duckdb
