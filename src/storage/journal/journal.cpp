#include "ledgerforge/storage/journal.hpp"

#include <algorithm>
#include <array>
#include <utility>

namespace ledgerforge::storage {
namespace {

constexpr std::size_t hard_group_records = 64;
constexpr std::size_t genesis_frame_size = wal_header_size + 8 + wal_trailer_size;
constexpr std::size_t min_mutation_frame_size = wal_header_size + 28 + wal_trailer_size;
constexpr std::size_t max_mutation_frame_size = wal_header_size + 44 + wal_trailer_size;

void validate_limits(JournalLimits limits) {
    if (limits.max_wal_bytes < genesis_frame_size || limits.max_wal_bytes > wal_max_value ||
        limits.max_group_records == 0 || limits.max_group_records > hard_group_records) {
        throw std::invalid_argument("invalid journal limits");
    }
}

// Use an absolute path so a relative ledger name has an actual parent to
// flush. Strip trailing separators without lexical folding of symlink/..
// components (which could change the directory meant by the caller).
std::filesystem::path directory_path(const std::filesystem::path& input) {
    if (input.empty()) {
        throw std::invalid_argument("empty ledger directory path");
    }
    auto path = std::filesystem::absolute(input);
    while (path.filename().empty() && path.parent_path() != path) {
        path = path.parent_path();
    }
    return path;
}

const WalRequestId& mutation_id(const WalRecord& record) {
    if (const auto* create = std::get_if<WalCreate>(&record.payload)) {
        return create->request_id;
    }
    if (const auto* transfer = std::get_if<WalTransfer>(&record.payload)) {
        return transfer->request_id;
    }
    throw std::invalid_argument("genesis cannot be appended as mutation");
}

bool valid_recovery_shape(std::uint64_t scanned_size, std::uint64_t valid_end,
                          std::uint64_t last_sequence, bool torn_tail,
                          JournalLimits limits) noexcept {
    if (scanned_size > limits.max_wal_bytes || valid_end > scanned_size ||
        valid_end < genesis_frame_size || last_sequence > wal_max_value) {
        return false;
    }
    const auto tail = scanned_size - valid_end;
    if ((torn_tail && (tail == 0 || tail >= wal_max_frame_size)) ||
        (!torn_tail && tail != 0)) {
        return false;
    }
    // A seq=0 journal contains exactly one genesis. Every other complete
    // record is between the fixed create and transfer frame lengths. Check
    // via division, avoiding overflow even for malicious large sequence.
    const auto mutation_bytes = valid_end - genesis_frame_size;
    if (last_sequence == 0) {
        return mutation_bytes == 0;
    }
    const auto minimum_records =
        mutation_bytes / max_mutation_frame_size +
        (mutation_bytes % max_mutation_frame_size != 0 ? 1U : 0U);
    return last_sequence >= minimum_records &&
           last_sequence <= mutation_bytes / min_mutation_frame_size;
}

} // namespace

Journal::Journal(LedgerLock&& lock, std::unique_ptr<FileOps> file, JournalLimits limits,
                 std::filesystem::path directory, DirectoryBarrier directory_barrier)
    : lock_(std::move(lock)), file_(std::move(file)), directory_(std::move(directory)),
      directory_barrier_(std::move(directory_barrier)), limits_(limits) {
    validate_limits(limits_);
    if (!lock_->owns_lock() || !file_ || !directory_barrier_) {
        throw std::invalid_argument("journal requires ledger lock, owned file and metadata barrier");
    }
}

JournalInitResult Journal::initialize(const std::filesystem::path& input,
                                      std::uint64_t supply, JournalLimits limits) {
    validate_limits(limits);
    const auto genesis = encode_wal_frame(WalRecord{0, WalGenesis{supply}});
    if (!genesis.ok() || genesis.frame.size != genesis_frame_size) {
        throw std::invalid_argument("invalid genesis supply");
    }

    const auto requested = directory_path(input);
    if (!std::filesystem::is_directory(requested.parent_path())) {
        throw std::invalid_argument("ledger parent directory must exist");
    }
    // This single operation provides exclusive creation. Never fall back to
    // opening an existing path, and never remove a failed initialization.
    if (!std::filesystem::create_directory(requested)) {
        throw std::invalid_argument("ledger directory already exists");
    }
    const auto directory = std::filesystem::canonical(requested);
    const auto parent = directory.parent_path();

    auto lock = LedgerLock::acquire(directory);
    auto file = std::make_unique<NativeFileOps>(DurableFile::create_new(directory / "ledger.wal"));
    auto journal = std::unique_ptr<Journal>(new Journal(std::move(lock), std::move(file), limits, directory));

    // On any exception the file and lock are released by RAII, but the
    // partially initialized directory and its bytes are deliberately retained.
    journal->file_->write_all(0, genesis.frame.view());
    journal->file_->sync();
    const auto ledger_sync = sync_directory(directory);
    const auto parent_sync = sync_directory(parent);

    journal->append_offset_ = genesis.frame.size;
    journal->last_sequence_ = 0;
    journal->state_ = JournalState::ready;
    return {std::move(journal), ledger_sync, parent_sync};
}

std::unique_ptr<Journal> Journal::open_existing(const std::filesystem::path& input,
                                                JournalLimits limits) {
    validate_limits(limits);
    const auto requested = directory_path(input);
    if (!std::filesystem::is_directory(std::filesystem::symlink_status(requested))) {
        throw std::invalid_argument("expected an existing ledger directory");
    }
    // Resolve a relative or /ledger/. path to the exact existing directory so
    // subsequent recovery barriers flush its true parent, not the ledger twice.
    const auto directory = std::filesystem::canonical(requested);
    // Init always creates ledger.lock. Reject a missing/nonregular lock file
    // instead of creating one in an abandoned bare directory. The native
    // acquire validates it again. External file replacement is out of scope.
    if (!std::filesystem::is_regular_file(
            std::filesystem::symlink_status(directory / "ledger.lock"))) {
        throw std::invalid_argument("expected an existing regular ledger.lock");
    }

    auto lock = LedgerLock::acquire(directory);
    // Acquire ownership before even opening/checking the WAL.
    auto file = std::make_unique<NativeFileOps>(DurableFile::open_existing(directory / "ledger.wal"));
    auto journal = std::unique_ptr<Journal>(new Journal(std::move(lock), std::move(file), limits, directory));
    (void)journal->size(); // refuse oversized or unreadable files; no repair
    return journal;
}

void Journal::require_ready() const {
    if (state_ != JournalState::ready) {
        throw std::logic_error("journal is not ready");
    }
}

void Journal::require_readable() const {
    if (state_ != JournalState::ready && state_ != JournalState::recovery_required) {
        throw std::logic_error("journal is closed or poisoned");
    }
}

std::uint64_t Journal::append_offset() const {
    require_ready();
    return append_offset_;
}

std::uint64_t Journal::last_sequence() const {
    require_ready();
    return last_sequence_;
}

std::uint64_t Journal::size() {
    require_readable();
    try {
        const auto actual = file_->size();
        if (actual > limits_.max_wal_bytes) {
            throw JournalCapacityError("physical WAL exceeds configured capacity");
        }
        if (state_ == JournalState::ready && actual != append_offset_) {
            throw std::runtime_error("physical WAL size differs from tracked append offset");
        }
        return actual;
    } catch (...) {
        state_ = JournalState::poisoned;
        throw;
    }
}

ReadResult Journal::read_exact(std::uint64_t offset, std::span<std::byte> bytes) {
    require_readable();
    // Do not reject a legal EOF read merely because its requested span reaches
    // past the current file end or configured cap. Only bound span and offset.
    if (bytes.size() > wal_max_frame_size || offset > limits_.max_wal_bytes ||
        offset > wal_max_value || bytes.size() > wal_max_value - offset) {
        throw std::out_of_range("journal read offset or span exceeds bound");
    }
    try {
        const auto result = file_->read_exact(offset, bytes);
        if (result.bytes_read > bytes.size() ||
            result.eof != (result.bytes_read < bytes.size())) {
            throw std::runtime_error("file operations violated exact-read contract");
        }
        return result;
    } catch (...) {
        state_ = JournalState::poisoned;
        throw;
    }
}

void Journal::append(std::span<const WalRecord> records) {
    require_ready();
    if (records.empty()) {
        throw std::invalid_argument("empty journal append group");
    }
    if (records.size() > limits_.max_group_records) {
        throw JournalCapacityError("journal append group limit");
    }

    // Fixed bounded preparation area. No file I/O or logical offset change
    // occurs until ALL records are canonical and the entire group fits.
    std::array<std::byte, hard_group_records * wal_max_frame_size> bytes{};
    std::array<WalRequestId, hard_group_records> ids{};
    std::size_t count = 0;
    std::size_t total = 0;
    auto sequence = last_sequence_;
    for (const auto& record : records) {
        if (sequence == wal_max_value) {
            throw JournalCapacityError("journal sequence exhausted");
        }
        if (record.sequence != ++sequence) {
            throw std::invalid_argument("noncontiguous journal sequence");
        }
        const auto& id = mutation_id(record);
        if (std::find(ids.begin(), ids.begin() + static_cast<std::ptrdiff_t>(count), id) !=
            ids.begin() + static_cast<std::ptrdiff_t>(count)) {
            throw std::invalid_argument("duplicate request ID in journal group");
        }
        ids[count++] = id;
        const auto encoded = encode_wal_frame(record);
        if (!encoded.ok()) {
            throw std::invalid_argument("noncanonical journal record");
        }
        if (encoded.frame.size == 0 || encoded.frame.size > bytes.size() - total) {
            throw std::logic_error("WAL codec exceeded bounded frame capacity");
        }
        std::copy_n(encoded.frame.bytes.begin(), encoded.frame.size,
                    bytes.begin() + static_cast<std::ptrdiff_t>(total));
        total += encoded.frame.size;
    }

    if (append_offset_ > limits_.max_wal_bytes ||
        total > limits_.max_wal_bytes - append_offset_ ||
        total > wal_max_value - append_offset_) {
        throw JournalCapacityError("WAL append exceeds configured byte capacity");
    }

    try {
        // Physically append only at our tracked end. Never overwrite a tail.
        if (file_->size() != append_offset_) {
            throw std::runtime_error("physical WAL size differs from tracked append offset");
        }
        file_->write_all(append_offset_, std::span<const std::byte>{bytes}.first(total));
    } catch (...) {
        state_ = JournalState::poisoned;
        throw;
    }

    // Logical position is advanced only after the entire native write
    // succeeds. These are appended (possibly unflushed) bytes, not commits.
    append_offset_ += total;
    last_sequence_ = sequence;
}

void Journal::sync() {
    require_ready();
    try {
        file_->sync();
    } catch (...) {
        state_ = JournalState::poisoned;
        throw;
    }
}

void Journal::finish_recovery(std::uint64_t scanned_size, std::uint64_t valid_end,
                              std::uint64_t last_sequence, bool torn_tail) {
    if (state_ != JournalState::recovery_required) {
        throw std::logic_error("journal is not awaiting recovery");
    }
    try {
        if (!valid_recovery_shape(scanned_size, valid_end, last_sequence, torn_tail, limits_)) {
            throw std::invalid_argument("invalid scanner recovery proof");
        }
        if (file_->size() != scanned_size) {
            throw std::runtime_error("WAL size changed after scan");
        }
        if (torn_tail) {
            file_->truncate(valid_end);
        }
        // Even a clean scan may have observed previously unsynced records.
        // A process-killed init may also have left a complete genesis before
        // namespace barriers. Flush the file first, then its directory and
        // actual parent, before publishing ready. Windows reports unsupported
        // namespace barriers; it has no directory-entry power-loss guarantee.
        file_->sync();
        (void)directory_barrier_(directory_);
        (void)directory_barrier_(directory_.parent_path());
    } catch (...) {
        state_ = JournalState::poisoned;
        throw;
    }

    append_offset_ = valid_end;
    last_sequence_ = last_sequence;
    state_ = JournalState::ready;
}

void Journal::close() {
    if (state_ == JournalState::closed) {
        return;
    }
    state_ = JournalState::closed;
    try {
        file_->close();
    } catch (...) {
        file_.reset(); // best-effort native destruction before releasing lock
        lock_.reset();
        throw;
    }
    file_.reset();
    lock_.reset();
}

} // namespace ledgerforge::storage
