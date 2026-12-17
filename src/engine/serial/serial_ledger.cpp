#include <ledgerforge/engine/serial_ledger.hpp>
#include <ledgerforge/storage/recovery.hpp>

#include <new>
#include <span>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <variant>

namespace ledgerforge::engine {
namespace {

storage::WalOutcome to_wal_outcome(domain::Status status) {
    switch (status) {
    case domain::Status::applied: return storage::WalOutcome::applied;
    case domain::Status::account_exists: return storage::WalOutcome::account_exists;
    case domain::Status::account_not_found: return storage::WalOutcome::account_not_found;
    case domain::Status::insufficient_funds: return storage::WalOutcome::insufficient_funds;
    case domain::Status::balance_overflow: return storage::WalOutcome::balance_overflow;
    default: throw std::logic_error("nonterminal status in fresh WAL decision");
    }
}

storage::WalRecord record_for(const domain::PreparedMutation& prepared) {
    const auto& decision = prepared.decision;
    if (!decision.needs_record || decision.replayed || !decision.sequence ||
        !domain::valid_mutation(prepared.mutation)) {
        throw std::logic_error("invalid fresh domain decision");
    }
    const auto status = to_wal_outcome(decision.status);
    const auto& mutation = prepared.mutation;
    if (const auto* create = std::get_if<domain::CreateAccount>(&mutation.payload)) {
        return storage::WalRecord{*decision.sequence,
            storage::WalCreate{mutation.request_id, status, create->account_id}};
    }
    if (const auto* transfer = std::get_if<domain::Transfer>(&mutation.payload)) {
        return storage::WalRecord{*decision.sequence,
            storage::WalTransfer{mutation.request_id, status,
                                 transfer->from, transfer->to, transfer->amount}};
    }
    throw std::logic_error("unsupported fresh mutation variant");
}

constexpr domain::Decision transient(domain::Status status) noexcept {
    return {status, std::nullopt, false, false};
}

static_assert(std::is_nothrow_copy_constructible_v<domain::Decision>);
static_assert(std::is_nothrow_destructible_v<domain::PreparedMutation>);
static_assert(std::is_nothrow_destructible_v<storage::WalRecord>);
static_assert(std::is_nothrow_copy_assignable_v<storage::WalRecord>);
static_assert(std::is_nothrow_copy_assignable_v<domain::Decision>);
static_assert(std::is_nothrow_copy_constructible_v<GroupResult>);
static_assert(std::is_nothrow_move_constructible_v<GroupResult>);
static_assert(std::is_nothrow_destructible_v<GroupResult>);

} // namespace

SerialInitResult SerialLedger::initialize(
    const std::filesystem::path& directory, domain::Amount supply,
    SerialLimits limits) {
    // All coordinator/domain allocations and genesis validation precede
    // directory creation. If native init fails, Journal retains any created
    // artifacts for offline inspection, not silent cleanup or reinitialization.
    auto coordinator = std::unique_ptr<SerialLedger>(new SerialLedger);
    auto ledger = std::make_unique<domain::Ledger>(supply, limits.domain_limits);
    auto initialized = storage::Journal::initialize(directory, supply, limits.journal_limits);
    coordinator->adopt_ready(std::move(initialized.journal), std::move(ledger));
    return {std::move(coordinator), initialized.ledger_directory_sync,
            initialized.parent_directory_sync};
}

SerialOpenResult SerialLedger::open_existing(
    const std::filesystem::path& directory, SerialLimits limits) {
    if (limits.domain_limits.max_accounts == 0) {
        throw std::invalid_argument("domain account capacity must include treasury");
    }
    auto coordinator = std::unique_ptr<SerialLedger>(new SerialLedger);
    auto journal = storage::Journal::open_existing(directory, limits.journal_limits);
    auto recovered = storage::RecoveryScanner::recover(*journal, limits.domain_limits);
    coordinator->adopt_ready(std::move(journal), std::move(recovered.ledger));
    return {std::move(coordinator), recovered.scanned_size,
            recovered.valid_end, recovered.repaired_tail};
}

void SerialLedger::adopt_ready(std::unique_ptr<storage::Journal> journal,
                              std::unique_ptr<domain::Ledger> ledger) {
    if (state_ != SerialState::closed || journal_ || ledger_ || !journal || !ledger ||
        journal->state() != storage::JournalState::ready ||
        journal->last_sequence() != ledger->info().sequence) {
        throw std::logic_error("cannot adopt inconsistent serial ledger state");
    }
    journal_ = std::move(journal);
    ledger_ = std::move(ledger);
    state_ = SerialState::ready;
}

void SerialLedger::require_ready() const {
    if (state_ != SerialState::ready) {
        throw std::logic_error("serial ledger is not ready");
    }
    try {
        if (!journal_ || !ledger_ || journal_->state() != storage::JournalState::ready ||
            journal_->last_sequence() != ledger_->info().sequence) {
            throw std::logic_error("journal/domain state disagreement");
        }
    } catch (...) {
        state_ = SerialState::poisoned;
        throw;
    }
}

std::size_t SerialLedger::max_group_jobs() const {
    require_ready();
    return journal_->limits().max_group_records;
}

domain::Decision SerialLedger::submit(const domain::Mutation& mutation) {
    return submit_group(std::span<const domain::Mutation>(&mutation, 1)).view().front();
}

GroupResult SerialLedger::submit_group(std::span<const domain::Mutation> mutations) {
    require_ready(); // Cached state + sequence getters only; no native I/O.
    const auto limits = journal_->limits();
    if (mutations.empty() || mutations.size() > serial_max_group_jobs ||
        mutations.size() > limits.max_group_records) {
        throw std::invalid_argument("serial group job count exceeds configured bound");
    }

    // Fixed storage, allocated before effects; no partial response escapes.
    GroupResult result;
    result.size_ = mutations.size();
    std::array<storage::WalRecord, serial_max_group_jobs> records{};
    std::size_t count = 0;
    std::uint64_t staged_bytes = 0;
    bool physical_size_checked = false;

    try {
        const auto base_sequence = journal_->last_sequence();
        const auto base_offset = journal_->append_offset();
        if (base_offset > limits.max_wal_bytes || base_offset > storage::wal_max_value ||
            base_sequence > domain::max_value) {
            throw std::logic_error("invalid cached journal bounds");
        }

        for (std::size_t i = 0; i < mutations.size(); ++i) {
            const auto prepared = ledger_->prepare(mutations[i]);
            auto response = prepared.decision;
            if (!response.needs_record) {
                // Duplicate/conflict may reference a hidden earlier group
                // record. Even these outcomes remain private until sync.
                result.decisions_[i] = response;
                continue;
            }

            const auto previous = ledger_->info().sequence;
            if (count > domain::max_value - base_sequence ||
                previous != base_sequence + count || previous >= domain::max_value ||
                !response.sequence || *response.sequence != previous + 1U ||
                count >= records.size()) {
                throw std::logic_error("fresh domain decision sequence disagreement");
            }
            const auto record = record_for(prepared);
            const auto encoded = storage::encode_wal_frame(record);
            if (!encoded.ok() || encoded.frame.size == 0 ||
                encoded.frame.size > storage::wal_max_frame_size) {
                throw std::logic_error("fresh domain decision is not canonical WAL");
            }

            // Exact per-job byte preflight against existing plus staged bytes.
            // A rejected larger candidate need not prevent a later smaller
            // candidate from fitting, and creates neither a receipt nor a gap.
            const auto available = limits.max_wal_bytes - base_offset;
            const auto native_available = storage::wal_max_value - base_offset;
            if (staged_bytes > available || staged_bytes > native_available) {
                throw std::logic_error("invalid staged journal bounds");
            }
            if (encoded.frame.size > available - staged_bytes ||
                encoded.frame.size > native_available - staged_bytes) {
                result.decisions_[i] = transient(domain::Status::capacity);
                continue;
            }

            // Only a fitting fresh candidate performs native I/O before
            // applying hidden state. One physical check suffices for the
            // single-caller batch; Journal::append rechecks before writing.
            if (!physical_size_checked) {
                if (journal_->size() != base_offset) {
                    throw std::logic_error("physical size and tracked append offset disagree");
                }
                physical_size_checked = true;
            }

            // Strong-guarantee domain allocation failure is per-job, not a
            // fatal batch abort. Earlier staged records remain private and
            // later requests can retry the failed ID without a sequence gap.
            try {
                ledger_->apply(prepared);
            } catch (const std::bad_alloc&) {
                result.decisions_[i] = transient(domain::Status::unavailable);
                continue;
            }

            response.needs_record = false;
            result.decisions_[i] = response;
            records[count++] = record;
            staged_bytes += encoded.frame.size; // Verified above before apply.
        }

        if (count != 0) {
            journal_->append(std::span<const storage::WalRecord>(records).first(count));
            journal_->sync();
        }
    } catch (...) {
        // Hidden state may have changed or native effects may be uncertain.
        // Never return any group result, even a preceding replay or refusal.
        state_ = SerialState::poisoned;
        throw;
    }

    // One barrier is the acknowledgment point for all fresh decisions. No
    // allocation, lookup, logging, or potentially throwing work follows it.
    return result;
}

AccountRead SerialLedger::get_account(domain::AccountId account_id) const {
    require_ready();
    if (account_id > domain::max_value) {
        throw std::invalid_argument("invalid account ID");
    }
    return {account_id, ledger_->balance(account_id), ledger_->info().sequence};
}

OutcomeRead SerialLedger::get_outcome(const domain::RequestId& request_id) const {
    require_ready();
    if (!domain::valid_request_id(request_id)) {
        throw std::invalid_argument("invalid request ID");
    }
    return {request_id, ledger_->outcome(request_id), ledger_->info().sequence};
}

domain::LedgerInfo SerialLedger::get_status() const {
    require_ready();
    return ledger_->info();
}

void SerialLedger::close() {
    if (state_ == SerialState::closed) {
        return;
    }
    state_ = SerialState::closed;
    ledger_.reset();
    auto journal = std::move(journal_);
    if (journal) {
        journal->close(); // Close releases ownership even when it reports failure.
    }
}

} // namespace ledgerforge::engine
