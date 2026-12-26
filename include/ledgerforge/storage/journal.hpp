#pragma once

#include "ledgerforge/storage/file_ops.hpp"
#include "ledgerforge/storage/ledger_lock.hpp"
#include "ledgerforge/storage/wal_codec.hpp"

#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>

namespace ledgerforge::storage {

enum class JournalState { recovery_required, ready, poisoned, closed };

struct JournalLimits {
    std::uint64_t max_wal_bytes = 256ULL * 1024ULL * 1024ULL;
    std::size_t max_group_records = 64;
};

class JournalCapacityError final : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

struct JournalInitResult;
class RecoveryScanner;
struct JournalTestAccess; // Defined only in tests.

// Single-owner physical journal, not a financial transaction engine. Caller
// owns synchronization and domain/receipt validation. All persistent I/O is
// through the owned FileOps, with the dedicated LedgerLock held. No raw file
// escape or mutable write/truncate API is exposed during recovery.
class Journal final {
public:
    // Create a fresh directory exclusively; its parent must exist. Failed init
    // leaves any created directory/file bytes in place for offline inspection.
    // On success the genesis frame and native file sync, plus directory/parent
    // barriers where supported, precede ready.
    [[nodiscard]] static JournalInitResult initialize(const std::filesystem::path& directory,
                                                      std::uint64_t supply,
                                                      JournalLimits limits = {});
    // Requires an existing directory, lock file and WAL; never creates a WAL
    // or initializes an abandoned directory. Starts recovery_required even
    // when the WAL appears complete. Only the validated scanner may finish it.
    [[nodiscard]] static std::unique_ptr<Journal> open_existing(
        const std::filesystem::path& directory, JournalLimits limits = {});

    ~Journal() noexcept = default;
    Journal(const Journal&) = delete;
    Journal& operator=(const Journal&) = delete;
    Journal(Journal&&) = delete;
    Journal& operator=(Journal&&) = delete;

    [[nodiscard]] JournalState state() const noexcept { return state_; }
    [[nodiscard]] JournalLimits limits() const noexcept { return limits_; }

    // Physical appended end and sequence, NOT committed/durable receipts.
    // Access only when ready; appending does not sync or acknowledge anything.
    [[nodiscard]] std::uint64_t append_offset() const;
    [[nodiscard]] std::uint64_t last_sequence() const;

    // Ready or recovery_required only. At most one bounded v1 frame per read;
    // a read may ask beyond the end, preserving the native partial/EOF result.
    [[nodiscard]] std::uint64_t size();
    [[nodiscard]] ReadResult read_exact(std::uint64_t offset, std::span<std::byte> bytes);

    // Nonempty group of at most the configured limit (hard limit 64).
    // Validate entire group before I/O, including contiguous sequences and
    // duplicate IDs within group; the domain owns history-wide uniqueness and
    // business correctness. Invalid/capacity preflight leaves state unchanged.
    // Native write success is NOT a sync, publication or durable client ack.
    void append(std::span<const WalRecord> records);
    void sync();

    // Explicit close never implies durability. Allowed even when poisoned and
    // idempotent. Releases/destroys file before the lock even when close fails.
    void close();

private:
    friend class RecoveryScanner;
    friend struct JournalTestAccess;
    // Production factories always use native sync_directory. Only the test
    // friend may inject this private, owned callback to prove barrier ordering.
    using DirectoryBarrier = std::function<DirectorySyncResult(const std::filesystem::path&)>;
    Journal(LedgerLock&& lock, std::unique_ptr<FileOps> file, JournalLimits limits,
            std::filesystem::path directory, DirectoryBarrier directory_barrier = sync_directory);

    // Only the trusted scanner (future recovery task) can call this after
    // fully validating genesis, all complete records and the exact physical
    // tail. Shape/size checks here are defensive, NOT semantic replay itself.
    // For a verified torn tail only, truncate from valid_end. Unconditionally
    // sync and then repeat directory/parent barriers on both clean and repaired
    // recovery before allowing append. A previously interrupted init may have
    // left a complete WAL without flushed directory entries. Windows namespace
    // barriers remain explicitly unsupported; no power-loss claim is made.
    void finish_recovery(std::uint64_t scanned_size, std::uint64_t valid_end,
                         std::uint64_t last_sequence, bool torn_tail);
    void require_ready() const;
    void require_readable() const;

    // Declaration order intentional: file destruction precedes lock release.
    std::optional<LedgerLock> lock_;
    std::unique_ptr<FileOps> file_;
    std::filesystem::path directory_; // canonical ledger path and actual parent
    DirectoryBarrier directory_barrier_;
    JournalLimits limits_;
    JournalState state_ = JournalState::recovery_required;
    std::uint64_t append_offset_ = 0;
    std::uint64_t last_sequence_ = 0;
};

struct JournalInitResult {
    std::unique_ptr<Journal> journal;
    DirectorySyncResult ledger_directory_sync;
    DirectorySyncResult parent_directory_sync;
};

} // namespace ledgerforge::storage
