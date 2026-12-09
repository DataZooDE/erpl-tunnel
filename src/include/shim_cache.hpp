#pragma once

// Verified placement of the embedded mesh shim in a persistent cache directory.
//
// Windows cannot delete a loaded DLL, so the shim lives in a content-addressed
// cache (<root>\<hash>\ts_shim.dll) that is reused across processes. That cache
// directory may have been created, or be writable, by someone else (an
// erpl_tunnel_shim_directory under ProgramData, for example). A cached file is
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

namespace erpl_tunnel {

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
    ShimNativeHandle handle;
    bool rewritten = false; // the file was missing or wrong and has been (re)written
};

// Make <dir>/<file_name> hold exactly the blob, and return it open and verified.
// `dir` must exist. Reuses a matching file; replaces a missing, mismatching or
// non-regular one atomically. Throws ShimFileError naming the file if it cannot
// be made to match (read-only directory, file locked by another process, ...);
// never returns a file whose content was not verified.
VerifiedShimFile PlaceVerifiedShim(const std::string &dir, const std::string &file_name,
                                   const unsigned char *blob, uint64_t len);

void CloseVerifiedShim(VerifiedShimFile &file);

} // namespace erpl_tunnel
