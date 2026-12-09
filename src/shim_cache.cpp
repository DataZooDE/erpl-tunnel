#include "shim_cache.hpp"

#include <atomic>
#include <cerrno>
#include <cstring>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace erpl_tunnel {

namespace {

constexpr size_t kChunk = 1u << 20;

std::atomic<unsigned> g_tmp_counter{0};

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

bool ReadAt0(Handle h, uint64_t &size, std::vector<unsigned char> &buf, const unsigned char *blob, uint64_t len) {
    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(h, &sz) || static_cast<uint64_t>(sz.QuadPart) != len) {
        return false;
    }
    size = len;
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

// Write the blob to a new file (fails if it exists), verify it through the same
// handle, and close it.
bool WriteNew(const std::string &path, const unsigned char *blob, uint64_t len, std::string &why) {
    const std::wstring w = FromUtf8(path);
    Handle h = CreateFileW(w.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        why = LastErrorText();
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

std::string ProcessId() {
    return std::to_string(GetCurrentProcessId());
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

bool ReadAt0(Handle fd, uint64_t &size, std::vector<unsigned char> &buf, const unsigned char *blob, uint64_t len) {
    struct stat st {};
    if (fstat(fd, &st) != 0 || static_cast<uint64_t>(st.st_size) != len) {
        return false;
    }
    size = len;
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

bool WriteNew(const std::string &path, const unsigned char *blob, uint64_t len, std::string &why) {
    const int fd = open(path.c_str(), O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0700);
    if (fd < 0) {
        why = std::strerror(errno);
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

std::string ProcessId() {
    return std::to_string(static_cast<long>(getpid()));
}

#endif

} // namespace

bool ShimHandleMatchesBlob(ShimNativeHandle handle, const unsigned char *blob, uint64_t len) {
    if (handle == kInvalid || blob == nullptr) {
        return false;
    }
    // Current Windows cache rule, extracted unchanged: the right size is taken as
    // the right file. (RED: the bytes are not compared yet.)
#if defined(_WIN32)
    LARGE_INTEGER sz{};
    return GetFileSizeEx(handle, &sz) && static_cast<uint64_t>(sz.QuadPart) == len;
#else
    struct stat st {};
    return fstat(handle, &st) == 0 && static_cast<uint64_t>(st.st_size) == len;
#endif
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
    std::string why = "it could not be verified";
    for (int attempt = 0; attempt < 3; attempt++) {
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
            why = "its content does not match the shim embedded in this extension build";
        } else if (!not_found) {
            why = open_why;
        }

        // Missing or wrong: write a fresh copy next to it, verify it, rename it over.
        const std::string tmp = path + ".tmp." + ProcessId() + "." + std::to_string(g_tmp_counter++);
        std::string write_why;
        if (!WriteNew(tmp, blob, len, write_why)) {
            throw ShimFileError("Tunnel: the mesh shim '" + path + "' " +
                                (not_found ? std::string("could not be written")
                                           : "is not usable (" + why + ") and could not be replaced") +
                                ": " + write_why);
        }
        std::string replace_why;
        if (!ReplaceWith(tmp, path, replace_why)) {
            RemoveFile(tmp);
            // Another process may hold a correct copy open (it is loading it); the
            // next round re-verifies whatever is there now.
            why = (not_found ? std::string("it could not be placed")
                             : "it is not usable (" + why + ") and could not be replaced") +
                  ": " + replace_why;
        }
    }
    throw ShimFileError("Tunnel: refusing to load the mesh shim '" + path + "': " + why);
}

void CloseVerifiedShim(VerifiedShimFile &file) {
    CloseH(file.handle);
    file.handle = kInvalid;
}

} // namespace erpl_tunnel
