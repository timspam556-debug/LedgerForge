#pragma once

#include <filesystem>
#include <stdexcept>

namespace ledgerforge::storage {

// Distinguish another owner from a failed native open, permissions error, etc.
class LedgerLockBusy final : public std::runtime_error {
public:
    LedgerLockBusy() : std::runtime_error("ledger lock is held by another owner") {}
};

// One process-wide ledger owner, using the separate ledger.lock file in an
// existing local ledger directory. Never replace or unlink this file while
// any process may own it. All WAL access must occur while this lock is held.
// Acquire is nonblocking; a competing owner gets LedgerLockBusy.
class LedgerLock {
public:
    [[nodiscard]] static LedgerLock acquire(const std::filesystem::path& directory);

    ~LedgerLock() noexcept;
    LedgerLock(LedgerLock&& other) noexcept;
    LedgerLock& operator=(LedgerLock&& other) noexcept;
    LedgerLock(const LedgerLock&) = delete;
    LedgerLock& operator=(const LedgerLock&) = delete;

    [[nodiscard]] bool owns_lock() const noexcept;

private:
#ifdef _WIN32
    using Handle = void*;
    static constexpr Handle invalid_handle = nullptr;
#else
    using Handle = int;
    static constexpr Handle invalid_handle = -1;
#endif
    explicit LedgerLock(Handle handle) noexcept : handle_(handle) {}
    void release_noexcept() noexcept;

    Handle handle_ = invalid_handle;
};

} // namespace ledgerforge::storage
