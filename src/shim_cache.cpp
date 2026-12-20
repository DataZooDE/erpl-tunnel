#include "shim_cache.hpp"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <random>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <aclapi.h>
#include <sddl.h>
#if defined(_MSC_VER)
#pragma comment(lib, "advapi32.lib")
#endif
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace quack_tunnel {

namespace {

constexpr size_t kChunk = 1u << 20;

// 64 random bits as hex, for temp-file names next to the cache file. Names are
// created exclusively and a taken one is skipped, so this only has to make them
// unguessable, which std::random_device does on every supported platform
// (getrandom / arc4random / RtlGenRandom underneath).
std::string RandomSuffix() {
    std::random_device rd;
    const uint64_t v = (static_cast<uint64_t>(rd()) << 32) ^ static_cast<uint64_t>(rd());
    char buf[17];
    std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(v));
    return buf;
}

#if defined(_WIN32)

using Handle = HANDLE;
const Handle kInvalid = INVALID_HANDLE_VALUE;

std::string ToUtf8(const std::wstring &w) {
    if (w.empty()) {
        return {};
    }
    const int need = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<size_t>(need > 0 ? need : 0), '\0');
    if (need > 0) {
        WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), &out[0], need, nullptr, nullptr);
    }
    return out;
}

std::wstring FromUtf8(const std::string &s) {
    if (s.empty()) {
        return {};
    }
    const int need = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring out(static_cast<size_t>(need > 0 ? need : 0), L'\0');
    if (need > 0) {
        MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), &out[0], need);
    }
    return out;
}

std::string ErrorText(DWORD code) {
    LPWSTR buf = nullptr;
    const DWORD n = FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_ALLOCATE_BUFFER |
                                       FORMAT_MESSAGE_IGNORE_INSERTS,
                                   nullptr, code, 0, reinterpret_cast<LPWSTR>(&buf), 0, nullptr);
    std::string out = (n != 0 && buf != nullptr) ? ToUtf8(std::wstring(buf, n)) : std::string();
    if (buf != nullptr) {
        LocalFree(buf);
    }
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r' || out.back() == ' ')) {
        out.pop_back();
    }
    return out.empty() ? ("error " + std::to_string(code)) : out;
}

std::string LastErrorText() {
    return ErrorText(GetLastError());
}

bool IsNotFound(DWORD e) {
    return e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND;
}

const char kSep = '\\';

// Open an existing file for verification. No FILE_SHARE_WRITE / FILE_SHARE_DELETE:
// while this handle is open nobody can change, rename, delete or replace the file.
// FILE_FLAG_OPEN_REPARSE_POINT: a symlink/junction is opened as itself (and then
// rejected below), never followed to a target outside the cache.
Handle OpenExisting(const std::string &path, std::string &why, bool &not_found) {
    const std::wstring w = FromUtf8(path);
    Handle h = CreateFileW(w.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        const DWORD e = GetLastError();
        not_found = IsNotFound(e);
        why = ErrorText(e);
        return kInvalid;
    }
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(h, &info) ||
        (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0) {
        why = "it is not a regular file";
        CloseHandle(h);
        return kInvalid;
    }
    return h;
}

void CloseH(Handle h) {
    if (h != kInvalid) {
        CloseHandle(h);
    }
}

bool ReadAt0(Handle h, std::vector<unsigned char> &buf, const unsigned char *blob, uint64_t len) {
    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(h, &sz) || static_cast<uint64_t>(sz.QuadPart) != len) {
        return false;
    }
    LARGE_INTEGER zero{};
    if (!SetFilePointerEx(h, zero, nullptr, FILE_BEGIN)) {
        return false;
    }
    uint64_t off = 0;
    while (off < len) {
        const DWORD want = static_cast<DWORD>((len - off) > kChunk ? kChunk : (len - off));
        DWORD got = 0;
        if (!ReadFile(h, buf.data(), want, &got, nullptr) || got != want) {
            return false;
        }
        if (std::memcmp(buf.data(), blob + off, want) != 0) {
            return false;
        }
        off += want;
    }
    // Nothing may follow (the size could have grown since GetFileSizeEx if anyone
    // else could write, which our share mode prevents; be strict anyway).
    unsigned char extra;
    DWORD got = 0;
    return ReadFile(h, &extra, 1, &got, nullptr) && got == 0;
}

// Write the blob to a new file (fails if it exists, setting `exists`), verify it
// through the same handle, and close it.
bool WriteNew(const std::string &path, const unsigned char *blob, uint64_t len, std::string &why, bool &exists) {
    const std::wstring w = FromUtf8(path);
    Handle h = CreateFileW(w.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        const DWORD e = GetLastError();
        exists = (e == ERROR_FILE_EXISTS || e == ERROR_ALREADY_EXISTS);
        why = ErrorText(e);
        return false;
    }
    uint64_t written = 0;
    while (written < len) {
        const DWORD chunk = static_cast<DWORD>((len - written) > kChunk ? kChunk : (len - written));
        DWORD got = 0;
        if (!WriteFile(h, blob + written, chunk, &got, nullptr) || got == 0) {
            why = LastErrorText();
            CloseHandle(h);
            DeleteFileW(w.c_str());
            return false;
        }
        written += got;
    }
    FlushFileBuffers(h);
    if (!ShimHandleMatchesBlob(h, blob, len)) {
        why = "the written file does not read back as the embedded shim";
        CloseHandle(h);
        DeleteFileW(w.c_str());
        return false;
    }
    CloseHandle(h);
    return true;
}

bool ReplaceWith(const std::string &tmp, const std::string &path, std::string &why) {
    if (MoveFileExW(FromUtf8(tmp).c_str(), FromUtf8(path).c_str(),
                    MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        return true;
    }
    why = LastErrorText();
    return false;
}

void RemoveFile(const std::string &path) {
    DeleteFileW(FromUtf8(path).c_str());
}

#else // POSIX

using Handle = int;
const Handle kInvalid = -1;
const char kSep = '/';

Handle OpenExisting(const std::string &path, std::string &why, bool &not_found) {
    // O_NOFOLLOW: a planted symlink is not followed. O_NONBLOCK: a planted FIFO
    // does not hang the open (it is then rejected as non-regular).
    const int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) {
        const int e = errno;
        not_found = (e == ENOENT);
        why = std::strerror(e);
        return kInvalid;
    }
    struct stat st {};
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        why = "it is not a regular file";
        close(fd);
        return kInvalid;
    }
    return fd;
}

void CloseH(Handle h) {
    if (h >= 0) {
        close(h);
    }
}

bool ReadAt0(Handle fd, std::vector<unsigned char> &buf, const unsigned char *blob, uint64_t len) {
    struct stat st {};
    if (fstat(fd, &st) != 0 || static_cast<uint64_t>(st.st_size) != len) {
        return false;
    }
    uint64_t off = 0;
    while (off < len) {
        const size_t want = static_cast<size_t>((len - off) > kChunk ? kChunk : (len - off));
        const ssize_t got = pread(fd, buf.data(), want, static_cast<off_t>(off));
        if (got < 0 && errno == EINTR) {
            continue;
        }
        if (got <= 0) {
            return false;
        }
        if (std::memcmp(buf.data(), blob + off, static_cast<size_t>(got)) != 0) {
            return false;
        }
        off += static_cast<uint64_t>(got);
    }
    unsigned char extra;
    return pread(fd, &extra, 1, static_cast<off_t>(len)) == 0;
}

bool WriteNew(const std::string &path, const unsigned char *blob, uint64_t len, std::string &why, bool &exists) {
    const int fd = open(path.c_str(), O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0700);
    if (fd < 0) {
        const int e = errno;
        exists = (e == EEXIST);
        why = std::strerror(e);
        return false;
    }
    uint64_t written = 0;
    while (written < len) {
        const ssize_t n = ::write(fd, blob + written, static_cast<size_t>(len - written));
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            why = std::strerror(n < 0 ? errno : EIO);
            close(fd);
            unlink(path.c_str());
            return false;
        }
        written += static_cast<uint64_t>(n);
    }
    if (!ShimHandleMatchesBlob(fd, blob, len)) {
        why = "the written file does not read back as the embedded shim";
        close(fd);
        unlink(path.c_str());
        return false;
    }
    close(fd);
    return true;
}

bool ReplaceWith(const std::string &tmp, const std::string &path, std::string &why) {
    if (rename(tmp.c_str(), path.c_str()) == 0) {
        return true;
    }
    why = std::strerror(errno);
    return false;
}

void RemoveFile(const std::string &path) {
    unlink(path.c_str());
}

#endif

} // namespace

bool ShimHandleMatchesBlob(ShimNativeHandle handle, const unsigned char *blob, uint64_t len) {
    if (handle == kInvalid || blob == nullptr) {
        return false;
    }
    std::vector<unsigned char> buf(static_cast<size_t>(len < kChunk ? (len == 0 ? 1 : len) : kChunk));
    return ReadAt0(handle, buf, blob, len);
}

VerifiedShimFile PlaceVerifiedShim(const std::string &dir, const std::string &file_name,
                                   const unsigned char *blob, uint64_t len) {
    std::string base = dir;
    while (base.size() > 1 && (base.back() == '/' || base.back() == kSep)) {
        base.pop_back();
    }
    const std::string path = base + kSep + file_name;

    // Bounded: a concurrent process placing the same (correct) file can make our
    // rename fail once; a file someone keeps wrong and locked must not loop forever.
    // Every replace is followed by another open + verify, including the last one.
    constexpr int kReplaceAttempts = 3;
    // A temp name someone else already created is skipped for a fresh random one.
    constexpr int kTempNameAttempts = 16;
    std::string state = "it could not be verified"; // what is wrong with the file at `path`
    std::string replace_error;                       // why the last replace failed, if it did
    bool ever_missing = false;
    for (int attempt = 0;; attempt++) {
        bool not_found = false;
        std::string open_why;
        const Handle h = OpenExisting(path, open_why, not_found);
        if (h != kInvalid) {
            if (ShimHandleMatchesBlob(h, blob, len)) {
                VerifiedShimFile out;
                out.path = path;
                out.handle = h;
                out.rewritten = attempt > 0;
                return out;
            }
            CloseH(h);
            state = "its content does not match the shim embedded in this extension build";
        } else if (not_found) {
            ever_missing = true;
            state = "it does not exist";
        } else {
            state = open_why;
        }
        if (attempt == kReplaceAttempts) {
            break;
        }

        // Missing or wrong: write a fresh copy next to it, verify it, rename it over.
        std::string tmp;
        std::string write_why;
        bool written = false;
        for (int n = 0; n < kTempNameAttempts && !written; n++) {
            tmp = path + ".tmp." + RandomSuffix();
            bool exists = false;
            written = WriteNew(tmp, blob, len, write_why, exists);
            if (!written && !exists) {
                break;
            }
        }
        if (!written) {
            throw ShimFileError("Tunnel: the mesh shim '" + path + "' " +
                                (not_found ? std::string("could not be written")
                                           : "is not usable (" + state + ") and could not be replaced") +
                                ": " + write_why);
        }
        std::string replace_why;
        if (ReplaceWith(tmp, path, replace_why)) {
            replace_error.clear();
        } else {
            RemoveFile(tmp);
            // Another process may hold a correct copy open (it is loading it); the
            // next round re-verifies whatever is there now.
            replace_error = replace_why;
        }
    }
    std::string msg = "Tunnel: refusing to load the mesh shim '" + path + "': " + state;
    if (!replace_error.empty()) {
        msg += "; it could not be " + std::string(ever_missing ? "placed" : "replaced") + ": " + replace_error;
    }
    throw ShimFileError(msg);
}

void CloseVerifiedShim(VerifiedShimFile &file) {
    CloseH(file.handle);
    file.handle = kInvalid;
}

#if !defined(_WIN32)

void CheckShimDirectoryIsSafe(const std::string &dir) {
    auto fail = [&](const std::string &why) {
        throw ShimFileError("Tunnel: could not use the mesh shim directory '" + dir +
                            "' (setting quack_tunnel_shim_directory): " + why);
    };
    // "dir/" would make the kernel follow a symlink despite O_NOFOLLOW.
    std::string path = dir;
    while (path.size() > 1 && path.back() == '/') {
        path.pop_back();
    }
    const int fd = open(path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        const int e = errno;
        struct stat lst {};
        if (lstat(path.c_str(), &lst) == 0 && S_ISLNK(lst.st_mode)) {
            fail("it is a symbolic link; set the real directory instead");
        }
        if (e == ENOTDIR) {
            fail("it is not a directory");
        }
        fail(std::strerror(e));
    }
    struct stat st {};
    const bool ok = fstat(fd, &st) == 0;
    const int e = errno;
    close(fd);
    if (!ok) {
        fail(std::strerror(e));
    }
    if (st.st_uid != geteuid() && st.st_uid != 0) {
        fail("it is owned by uid " + std::to_string(static_cast<long>(st.st_uid)) +
             ", not by this process's user (uid " + std::to_string(static_cast<long>(geteuid())) +
             ") or root");
    }
    if ((st.st_mode & (S_IWGRP | S_IWOTH)) != 0 && (st.st_mode & S_ISVTX) == 0) {
        fail("it is group- or world-writable without the sticky bit, so another user could replace the "
             "shim between its check and loading; make it private (chmod 700)");
    }
}

#else

namespace {

std::wstring SidToString(PSID sid) {
    LPWSTR s = nullptr;
    if (!ConvertSidToStringSidW(sid, &s)) {
        return {};
    }
    std::wstring out(s);
    LocalFree(s);
    return out;
}

std::wstring CurrentUserSid(std::string &why) {
    HANDLE tok = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) {
        why = LastErrorText();
        return {};
    }
    DWORD n = 0;
    GetTokenInformation(tok, TokenUser, nullptr, 0, &n);
    std::vector<unsigned char> buf(n == 0 ? 1 : n);
    std::wstring sid;
    if (GetTokenInformation(tok, TokenUser, buf.data(), n, &n)) {
        sid = SidToString(reinterpret_cast<TOKEN_USER *>(buf.data())->User.Sid);
    }
    if (sid.empty()) {
        why = LastErrorText();
    }
    CloseHandle(tok);
    return sid;
}

} // namespace

std::string MakePrivateShimSubdirectory(const std::string &root, const std::string &name) {
    std::string base = root;
    while (base.size() > 3 && (base.back() == '/' || base.back() == '\\')) {
        base.pop_back();
    }
    const std::string dir = base + ((base.back() == '/' || base.back() == '\\') ? "" : "\\") + name;
    auto fail = [&](const std::string &why) {
        throw ShimFileError("Tunnel: could not prepare the mesh shim cache directory '" + dir + "' in '" + root +
                            "' (setting quack_tunnel_shim_directory): " + why);
    };

    std::string why;
    const std::wstring user = CurrentUserSid(why);
    if (user.empty()) {
        fail("could not determine the current user: " + why);
    }
    // Full control for this user, SYSTEM and Administrators; nothing inherited from
    // the root (P = protected); inherited by the files placed inside (OICI).
    const std::wstring sddl = L"D:P(A;OICI;FA;;;" + user + L")(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)";
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &sd, nullptr)) {
        fail("could not build its access control list: " + LastErrorText());
    }
    struct SdGuard {
        PSECURITY_DESCRIPTOR sd;
        ~SdGuard() { LocalFree(sd); }
    } sd_guard {sd};

    const std::wstring wdir = FromUtf8(dir);
    SECURITY_ATTRIBUTES sa {sizeof(sa), sd, FALSE};
    if (CreateDirectoryW(wdir.c_str(), &sa)) {
        return dir;
    }
    const DWORD create_err = GetLastError();
    if (create_err != ERROR_ALREADY_EXISTS) {
        fail(ErrorText(create_err));
    }

    // It already exists: adopt it only if it is a plain directory that this user
    // (or SYSTEM/Administrators) owns, then give it the same protected DACL.
    // FILE_FLAG_OPEN_REPARSE_POINT: a junction or symlink is opened as itself.
    HANDLE h = CreateFileW(wdir.c_str(), READ_CONTROL | WRITE_DAC, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        fail("it exists but cannot be secured: " + LastErrorText());
    }
    struct HandleGuard {
        HANDLE h;
        ~HandleGuard() { CloseHandle(h); }
    } h_guard {h};
    BY_HANDLE_FILE_INFORMATION info {};
    if (!GetFileInformationByHandle(h, &info) || (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0 ||
        (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
        fail("it is not a plain directory (a file, junction or symbolic link is in its place)");
    }
    PSID owner = nullptr;
    PSECURITY_DESCRIPTOR owner_sd = nullptr;
    const DWORD rc = GetSecurityInfo(h, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION, &owner, nullptr, nullptr,
                                     nullptr, &owner_sd);
    if (rc != ERROR_SUCCESS) {
        fail("could not read its owner: " + ErrorText(rc));
    }
    const std::wstring owner_sid = SidToString(owner);
    LocalFree(owner_sd);
    if (owner_sid != user && owner_sid != L"S-1-5-18" && owner_sid != L"S-1-5-32-544") {
        fail("it is owned by " + ToUtf8(owner_sid) + ", not by this user (" + ToUtf8(user) +
             "), SYSTEM or Administrators");
    }
    BOOL present = FALSE;
    BOOL defaulted = FALSE;
    PACL dacl = nullptr;
    if (!GetSecurityDescriptorDacl(sd, &present, &dacl, &defaulted) || !present) {
        fail("could not build its access control list: " + LastErrorText());
    }
    const DWORD set_rc = SetSecurityInfo(h, SE_FILE_OBJECT,
                                         DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, nullptr,
                                         nullptr, dacl, nullptr);
    if (set_rc != ERROR_SUCCESS) {
        fail("could not restrict its access control list: " + ErrorText(set_rc));
    }
    return dir;
}

#endif

} // namespace quack_tunnel
