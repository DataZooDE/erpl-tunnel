#pragma once

// Verified placement of the embedded mesh shim in a persistent cache directory.
//
// Windows cannot delete a loaded DLL, so the shim lives in a content-addressed
// cache (<root>\<hash>\ts_shim.dll) that is reused across processes. That cache
// directory may have been created, or be writable, by someone else (an
// quack_tunnel_shim_directory under ProgramData, for example). A cached file is
// therefore never trusted: its bytes are compared with the blob embedded in this
// extension, a mismatching file is replaced atomically (temp file in the same
// directory, verified, renamed over), and the file is handed back still open, so
// that the caller can load exactly what was verified.
//
// DuckDB-free so the Catch2 core tests can compile it on their own. Production
// uses it on Windows; the POSIX half exists so the same algorithm runs in the
// core tests on Linux/macOS, where the extension itself extracts to an unlinked
// temp file instead (mesh_loader.cpp).

#include <cstdint>
#include <stdexcept>
#include <string>

namespace quack_tunnel {

struct ShimFileError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

#if defined(_WIN32)
using ShimNativeHandle = void *; // HANDLE
#else
using ShimNativeHandle = int; // file descriptor
#endif

// True if the open file holds exactly `len` bytes equal to `blob`. Reads from
// offset 0 through the handle (never by path), so it checks the very file the
// caller holds. Exact byte comparison: the blob is in memory anyway, and this is
// as cheap as hashing it and needs no crypto library.
bool ShimHandleMatchesBlob(ShimNativeHandle handle, const unsigned char *blob, uint64_t len);

// A shim file whose content was verified to equal the embedded blob, still open
// through `handle`. On Windows the handle is opened without FILE_SHARE_WRITE and
// FILE_SHARE_DELETE, so nobody can modify, rename, delete or replace the file
// (or rename its directory) until CloseVerifiedShim().
struct VerifiedShimFile {
    std::string path; // UTF-8
#if defined(_WIN32)
    ShimNativeHandle handle = reinterpret_cast<ShimNativeHandle>(static_cast<intptr_t>(-1)); // INVALID_HANDLE_VALUE
#else
    ShimNativeHandle handle = -1;
#endif
    bool rewritten = false; // the file was missing or wrong and has been (re)written
};

// Make <dir>/<file_name> hold exactly the blob, and return it open and verified.
// `dir` must exist. Reuses a matching file; replaces a missing, mismatching or
// non-regular one atomically: the fresh copy goes to <file_name>.tmp.<random> in
// the same directory (created exclusively; a name someone already took is skipped
// for another one), is read back, then renamed over. Every replace is followed by
// a re-verification. Throws ShimFileError naming the file if it cannot be made to
// match (read-only directory, file locked by another process, ...); never returns
// a file whose content was not verified.
VerifiedShimFile PlaceVerifiedShim(const std::string &dir, const std::string &file_name,
                                   const unsigned char *blob, uint64_t len);

void CloseVerifiedShim(VerifiedShimFile &file);

// The value of quack_tunnel_shim_directory must be empty (= the platform default)
// or an absolute path: a relative one would be resolved against whatever the
// working directory is at the first mesh activation. POSIX: "/...". Windows:
// "X:\..." or "X:/...", or a UNC path "\\server\share\..."; the drive-relative
// "C:dir" and the current-drive-rooted "\dir" are not absolute. Header-only: the
// setting is validated in SSH-only builds too, which do not compile this unit.
inline bool IsAbsoluteShimDirectory(const std::string &dir) {
    if (dir.empty()) {
        return true;
    }
#if defined(_WIN32)
    auto sep = [](char c) { return c == '\\' || c == '/'; };
    const bool drive = dir.size() >= 3 &&
                       ((dir[0] >= 'A' && dir[0] <= 'Z') || (dir[0] >= 'a' && dir[0] <= 'z')) &&
                       dir[1] == ':' && sep(dir[2]);
    const bool unc = dir.size() >= 3 && sep(dir[0]) && sep(dir[1]) && !sep(dir[2]);
    return drive || unc;
#else
    return dir[0] == '/';
#endif
}

#if !defined(_WIN32)
// quack_tunnel_shim_directory on Unix: the shim is written there and loaded from
// there (macOS by path), so nobody else may be able to swap files in it. Opens the
// directory with O_DIRECTORY|O_NOFOLLOW and checks it with fstat: it must be a
// real directory (not a symlink), owned by this process's effective user or root,
// and not group/other-writable unless the sticky bit is set (like /tmp). Throws
// ShimFileError naming the directory otherwise.
void CheckShimDirectoryIsSafe(const std::string &dir);
#else
// Create <root>\<name> (the content-addressed shim directory under a user-supplied
// quack_tunnel_shim_directory) with a protected DACL granting full control to this
// user, SYSTEM and Administrators only, so that other users of a shared root
// cannot plant files in it. An existing directory is adopted only if it is a plain
// directory (no junction/symlink) owned by this user, SYSTEM or Administrators;
// its DACL is then replaced the same way. Returns the directory path (UTF-8).
// Throws ShimFileError naming the directory otherwise.
std::string MakePrivateShimSubdirectory(const std::string &root, const std::string &name);
#endif

} // namespace quack_tunnel
