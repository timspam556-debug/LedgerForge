#include "ledgerforge/storage/ledger_lock.hpp"

#include "native_io.hpp"

#include <utility>
#ifndef _WIN32
#include <sys/file.h>
#endif

namespace ledgerforge::storage {

LedgerLock LedgerLock::acquire(const std::filesystem::path& directory) {
    const auto path = directory / "ledger.lock";
#ifdef _WIN32
    // Do not allow deletion/replacement by another ordinary open handle, but
    // allow another participant to open the existing file and test its lock.
    auto handle = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE,
                              FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        detail::throw_win_error("CreateFileW(ledger.lock)");
    }
#else
    int handle;
    do {
        handle = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK, 0600);
    } while (handle < 0 && errno == EINTR);
    if (handle < 0) {
        detail::throw_posix_error("open ledger.lock");
    }
#endif
    detail::HandleGuard guard(handle);
    detail::require_regular_file(handle);
#ifdef _WIN32
    // A one-byte range starting at zero is valid even for the empty lock file.
    OVERLAPPED range{};
    if (!LockFileEx(handle, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY,
                    0, 1, 0, &range)) {
        const auto error = GetLastError();
        if (error == ERROR_LOCK_VIOLATION) {
            throw LedgerLockBusy();
        }
        detail::throw_win_error("LockFileEx", error);
    }
#else
    int rc;
    do {
        rc = ::flock(handle, LOCK_EX | LOCK_NB);
    } while (rc < 0 && errno == EINTR);
    if (rc != 0) {
        const auto error = errno;
        if (error == EWOULDBLOCK || error == EAGAIN) {
            throw LedgerLockBusy();
        }
        detail::throw_posix_error("flock", error);
    }
#endif
    return LedgerLock(guard.release());
}

LedgerLock::~LedgerLock() noexcept { release_noexcept(); }
LedgerLock::LedgerLock(LedgerLock&& other) noexcept
    : handle_(std::exchange(other.handle_, invalid_handle)) {}
LedgerLock& LedgerLock::operator=(LedgerLock&& other) noexcept {
    if (this != &other) {
        release_noexcept();
        handle_ = std::exchange(other.handle_, invalid_handle);
    }
    return *this;
}
bool LedgerLock::owns_lock() const noexcept {
    return handle_ != invalid_handle;
}
void LedgerLock::release_noexcept() noexcept {
    const auto handle = std::exchange(handle_, invalid_handle);
#ifdef _WIN32
    if (handle != invalid_handle) {
        OVERLAPPED range{};
        (void)UnlockFileEx(handle, 0, 1, 0, &range);
    }
#endif
    // Closing also releases this owner's lock. POSIX flock is associated with
    // an open file description; this noncopyable adapter creates no dup handles.
    detail::close_noexcept(handle);
}

} // namespace ledgerforge::storage
