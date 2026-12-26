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

domain::Decision SerialLedger::submit(const domain::Mutation& mutation) {
    require_ready(); // Cached state + sequence getters only; no native I/O.
    const auto prepared = ledger_->prepare(mutation);
    if (!prepared.decision.needs_record) {
        // Invalid, replay, conflict, or domain capacity never writes or flushes.
        return prepared.decision;
    }

    auto response = prepared.decision;
    response.needs_record = false;
    storage::WalRecord record;
    try {
        const auto previous = ledger_->info().sequence;
        if (previous >= domain::max_value || !response.sequence ||
            *response.sequence != previous + 1U ||
            journal_->last_sequence() != previous) {
            throw std::logic_error("fresh decision sequence disagreement");
        }
        record = record_for(prepared);
        const auto encoded = storage::encode_wal_frame(record);
        if (!encoded.ok() || encoded.frame.size == 0 ||
            encoded.frame.size > storage::wal_max_frame_size) {
            throw std::logic_error("fresh domain decision is not canonical WAL");
        }

        // Predictable cap failure must be a true no-op, without even a
        // physical size call. The byte limit includes genesis. Check offset
        // validity before subtracting and only then test the exact next frame.
        const auto offset = journal_->append_offset();
        const auto limits = journal_->limits();
        if (offset > limits.max_wal_bytes || offset > storage::wal_max_value ||
            limits.max_group_records == 0) {
            throw std::logic_error("invalid cached journal bounds");
        }
        if (encoded.frame.size > limits.max_wal_bytes - offset ||
            encoded.frame.size > storage::wal_max_value - offset) {
            return transient(domain::Status::capacity);
        }
        // Only a fitting fresh candidate performs native size verification,
        // before any hidden logical state mutation.
        if (journal_->size() != offset) {
            throw std::logic_error("physical size and tracked append offset disagree");
        }
    } catch (...) {
        state_ = SerialState::poisoned;
        throw;
    }

    // Apply while private to this single-caller coordinator, before any file
    // write. Ledger::apply gives a strong logical exception guarantee for
    // allocation failures. Only this narrow bad_alloc path is a safe
    // transient refusal; no append/sync has started and state is unchanged.
    try {
        ledger_->apply(prepared);
    } catch (const std::bad_alloc&) {
        return transient(domain::Status::unavailable);
    } catch (...) {
        state_ = SerialState::poisoned;
        throw;
    }

    try {
        // Journal revalidates the bounded frame/offset without allocating and
        // checks physical end again before the native write. Even unexpected
        // capacity/validation failure here is fatal: hidden state changed.
        journal_->append(std::span<const storage::WalRecord>(&record, 1));
        journal_->sync();
    } catch (...) {
        state_ = SerialState::poisoned;
        throw; // Unknown effects; never return a terminal outcome or rollback.
    }

    // Successful native barrier is the only acknowledgment point. Everything
    // needed for this trivial response was prepared before apply and I/O.
    // No alloc, logging, lookup, or other potentially throwing work here.
    return response;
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
