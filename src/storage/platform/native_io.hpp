#pragma once

#include <cerrno>
#include <system_error>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace ledgerforge::storage::detail {

#ifdef _WIN32
using NativeHandle = HANDLE;
inline constexpr NativeHandle invalid_handle = nullptr;

[[noreturn]] inline void throw_win_error(const char* operation, DWORD error = GetLastError()) {
    throw std::system_error(static_cast<int>(error), std::system_category(), operation);
}

inline void close_noexcept(NativeHandle handle) noexcept {
    if (handle != invalid_handle) {
        (void)CloseHandle(handle);
    }
}
inline void close_checked(NativeHandle handle) {
    if (handle != invalid_handle && !CloseHandle(handle)) {
        throw_win_error("CloseHandle");
    }
}
inline void require_regular_file(NativeHandle handle) {
    SetLastError(ERROR_SUCCESS);
    const auto type = GetFileType(handle);
    if (type == FILE_TYPE_UNKNOWN && GetLastError() != ERROR_SUCCESS) {
        throw_win_error("GetFileType");
    }
    if (type != FILE_TYPE_DISK) {
        throw std::system_error(std::make_error_code(std::errc::invalid_argument),
                                "expected a regular local file");
    }
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(handle, &info)) {
        throw_win_error("GetFileInformationByHandle");
    }
    if ((info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT |
                                  FILE_ATTRIBUTE_DEVICE)) != 0) {
        throw std::system_error(std::make_error_code(std::errc::invalid_argument),
                                "expected a regular non-reparse file");
    }
}
#else
using NativeHandle = int;
inline constexpr NativeHandle invalid_handle = -1;

[[noreturn]] inline void throw_posix_error(const char* operation, int error = errno) {
    throw std::system_error(error, std::generic_category(), operation);
}
inline void close_noexcept(NativeHandle handle) noexcept {
    if (handle != invalid_handle) {
        // Linux releases the descriptor even on EINTR. Never retry close:
        // the descriptor number may already belong to another open file.
        (void)::close(handle);
    }
}
inline void close_checked(NativeHandle handle) {
    if (handle != invalid_handle && ::close(handle) != 0) {
        throw_posix_error("close");
    }
}

[[nodiscard]] inline struct stat stat_handle(NativeHandle handle) {
    struct stat info{};
    int rc;
    do {
        rc = ::fstat(handle, &info);
    } while (rc < 0 && errno == EINTR);
    if (rc < 0) {
        throw_posix_error("fstat");
    }
    return info;
}

inline void require_regular_file(NativeHandle handle) {
    if (!S_ISREG(stat_handle(handle).st_mode)) {
        throw std::system_error(std::make_error_code(std::errc::invalid_argument),
                                "expected a regular file");
    }
}
inline void sync_handle(NativeHandle handle) {
    int rc;
    do {
        rc = ::fsync(handle);
    } while (rc < 0 && errno == EINTR);
    if (rc != 0) {
        throw_posix_error("fsync");
    }
}
#endif

// Guard native resources immediately after acquisition, even if a subsequent
// file-type check or allocation throws.
class HandleGuard {
public:
    explicit HandleGuard(NativeHandle handle) noexcept : handle_(handle) {}
    ~HandleGuard() noexcept { close_noexcept(handle_); }
    HandleGuard(const HandleGuard&) = delete;
    HandleGuard& operator=(const HandleGuard&) = delete;

    [[nodiscard]] NativeHandle get() const noexcept { return handle_; }
    [[nodiscard]] NativeHandle release() noexcept {
        const auto handle = handle_;
        handle_ = invalid_handle;
        return handle;
    }

private:
    NativeHandle handle_;
};
} // namespace ledgerforge::storage::detail
