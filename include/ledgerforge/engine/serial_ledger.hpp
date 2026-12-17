#pragma once

#include <ledgerforge/domain/ledger.hpp>
#include <ledgerforge/storage/journal.hpp>

#include <array>
#include <cstddef>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>

namespace ledgerforge::engine {

enum class SerialState { ready, poisoned, closed };

struct SerialLimits {
    domain::Limits domain_limits{};
    storage::JournalLimits journal_limits{};
};

struct AccountRead {
    domain::AccountId account_id;
    std::optional<domain::Amount> balance;
    domain::CommitSeq observed_seq;
};

struct OutcomeRead {
    domain::RequestId request_id;
    std::optional<domain::Receipt> receipt;
    domain::CommitSeq observed_seq;
};

inline constexpr std::size_t serial_max_group_jobs = 64;

// Fixed-capacity owning result. Only the valid prefix is exposed, in input
// order; a view is valid for the lifetime of the result object.
class GroupResult final {
public:
    [[nodiscard]] std::size_t size() const noexcept { return size_; }
    [[nodiscard]] std::span<const domain::Decision> view() const noexcept {
        return std::span<const domain::Decision>(decisions_).first(size_);
    }
private:
    friend class SerialLedger;
    std::array<domain::Decision, serial_max_group_jobs> decisions_{};
    std::size_t size_{};
};

struct SerialInitResult;
struct SerialOpenResult;
struct SerialLedgerTestAccess; // Defined only by integration tests.

// Single-node, single-caller durable coordinator. No concurrent member calls
// (including reads, close, or state), no raw Journal/Ledger access, and no
// implicit initialization on reopen. Native flush semantics define supported
// durability; this is not protection against arbitrary hardware/power loss.
class SerialLedger final {
public:
    // Explicit native init; domain and coordinator allocated before filesystem
    // side effects. Preserve Journal's namespace barrier result/caveat.
    [[nodiscard]] static SerialInitResult initialize(
        const std::filesystem::path& directory, domain::Amount supply,
        SerialLimits limits = {});
    // Requires existing locked Journal, full semantic scanner replay and its
    // recovery barriers before publishing a ready coordinator.
    [[nodiscard]] static SerialOpenResult open_existing(
        const std::filesystem::path& directory, SerialLimits limits = {});

    ~SerialLedger() noexcept = default;
    SerialLedger(const SerialLedger&) = delete;
    SerialLedger& operator=(const SerialLedger&) = delete;
    SerialLedger(SerialLedger&&) = delete;
    SerialLedger& operator=(SerialLedger&&) = delete;

    [[nodiscard]] SerialState state() const noexcept { return state_; }

    // Healthy cached bound, without native I/O. Used before sole ownership
    // is transferred to a concurrent worker.
    [[nodiscard]] std::size_t max_group_jobs() const;

    // Nonfresh outcomes allocate no record and perform no native I/O. A
    // predictable capacity failure has no effect; strong-guarantee domain
    // allocation failure before any append returns UNAVAILABLE without seq.
    // Fresh terminal decisions are only returned after successful native sync,
    // with needs_record normalized false. On any uncertain I/O or internal
    // failure after hidden apply, poison and throw; caller must treat outcome
    // as unknown, close and recover, never assume rollback.
    [[nodiscard]] domain::Decision submit(const domain::Mutation& mutation);

    // All jobs (including replays/conflicts/transient refusals) count toward
    // the configured group limit, bounded by 64. Empty/excess is invalid
    // before effects. Single-caller FIFO evaluation against hidden staged
    // state, one append and one sync for all fresh decisions. No result is
    // published before the barrier. A failed barrier poisons the coordinator;
    // no caller may infer rollback of complete unacknowledged WAL frames.
    // The input span must remain valid throughout this synchronous call.
    [[nodiscard]] GroupResult submit_group(std::span<const domain::Mutation> mutations);

    // Healthy-state snapshots; invalid read IDs throw invalid_argument.
    // Poisoned/closed instances reject every query and mutation with a
    // logic_error, never returning partially staged/uncertain state.
    [[nodiscard]] AccountRead get_account(domain::AccountId account_id) const;
    [[nodiscard]] OutcomeRead get_outcome(const domain::RequestId& request_id) const;
    [[nodiscard]] domain::LedgerInfo get_status() const;

    // Idempotent, including on a poisoned instance. Never a commit or sync;
    // release file/lock even if native close throws.
    void close();

private:
    friend struct SerialLedgerTestAccess;

    SerialLedger() noexcept = default;

    // Only the native factories, or test-only friend using an actual scanner
    // result and its locked Journal, may install state. No public bypass of
    // recovery, no arbitrary mutable state exposure.
    void adopt_ready(std::unique_ptr<storage::Journal> journal,
                     std::unique_ptr<domain::Ledger> ledger);
    void require_ready() const;

    // Destruction order: domain is discarded before Journal releases its lock.
    std::unique_ptr<storage::Journal> journal_;
    std::unique_ptr<domain::Ledger> ledger_;
    mutable SerialState state_ = SerialState::closed;
};

struct SerialInitResult {
    std::unique_ptr<SerialLedger> ledger;
    storage::DirectorySyncResult ledger_directory_sync;
    storage::DirectorySyncResult parent_directory_sync;
};

struct SerialOpenResult {
    std::unique_ptr<SerialLedger> ledger;
    std::uint64_t scanned_size;
    std::uint64_t valid_end;
    bool repaired_tail;
};

} // namespace ledgerforge::engine
