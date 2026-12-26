#include "ledgerforge/storage/recovery.hpp"

#include <algorithm>
#include <array>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace ledgerforge::storage {
namespace {

constexpr std::string_view reason_name(RecoveryFailure reason) noexcept {
    switch (reason) {
    case RecoveryFailure::invalid_state: return "journal is not awaiting recovery";
    case RecoveryFailure::invalid_limits: return "invalid recovery limits";
    case RecoveryFailure::missing_genesis: return "missing genesis";
    case RecoveryFailure::incomplete_genesis: return "incomplete genesis";
    case RecoveryFailure::unexpected_genesis: return "unexpected genesis in mutation history";
    case RecoveryFailure::corrupt_frame: return "corrupt WAL frame";
    case RecoveryFailure::snapshot_changed: return "physical WAL changed during scan";
    case RecoveryFailure::eof_unprovable: return "physical end of file cannot be proven";
    case RecoveryFailure::capacity_exceeded: return "configured recovery capacity exceeded";
    case RecoveryFailure::replay_mismatch: return "recorded decision disagrees with semantic replay";
    case RecoveryFailure::invariant_mismatch: return "recovered ledger invariants disagree";
    case RecoveryFailure::sequence_exhausted: return "WAL sequence exhausted";
    case RecoveryFailure::codec_contract: return "WAL codec returned an inconsistent result";
    }
    return "unknown recovery error";
}

constexpr std::string_view codec_error_name(WalCodecError error) noexcept {
    switch (error) {
    case WalCodecError::none: return "none";
    case WalCodecError::short_input: return "short_input";
    case WalCodecError::invalid_magic: return "invalid_magic";
    case WalCodecError::unsupported_version: return "unsupported_version";
    case WalCodecError::unknown_type: return "unknown_type";
    case WalCodecError::invalid_length: return "invalid_length";
    case WalCodecError::invalid_sequence: return "invalid_sequence";
    case WalCodecError::sequence_mismatch: return "sequence_mismatch";
    case WalCodecError::invalid_header_crc: return "invalid_header_crc";
    case WalCodecError::invalid_frame_crc: return "invalid_frame_crc";
    case WalCodecError::invalid_trailer: return "invalid_trailer";
    case WalCodecError::invalid_reserved: return "invalid_reserved";
    case WalCodecError::invalid_outcome: return "invalid_outcome";
    case WalCodecError::invalid_payload: return "invalid_payload";
    }
    return "unknown";
}

std::string error_message(std::uint64_t offset, RecoveryFailure reason,
                          std::optional<WalCodecError> codec_error) {
    auto message = "WAL recovery at offset " + std::to_string(offset) + ": " +
                   std::string(reason_name(reason));
    if (codec_error) {
        message += " (";
        message += codec_error_name(*codec_error);
        message += ')';
    }
    return message;
}

domain::Status replay_outcome(WalOutcome outcome, std::uint64_t offset) {
    // Explicit mapping; never accept arbitrary underlying integral values.
    switch (outcome) {
    case WalOutcome::applied: return domain::Status::applied;
    case WalOutcome::account_exists: return domain::Status::account_exists;
    case WalOutcome::account_not_found: return domain::Status::account_not_found;
    case WalOutcome::insufficient_funds: return domain::Status::insufficient_funds;
    case WalOutcome::balance_overflow: return domain::Status::balance_overflow;
    }
    throw RecoveryError(offset, RecoveryFailure::codec_contract);
}

bool known_genesis_prefix(std::span<const std::byte> bytes) noexcept {
    // Header's little-endian type starts at byte 6. The stateless codec can
    // report incomplete before the full sequence is present. In the context
    // of an already valid genesis, a second genesis is impossible even if
    // its header is torn. The low byte alone identifies it among v1 types.
    return bytes.size() > 6 && bytes[6] == std::byte{1} &&
           (bytes.size() == 7 || bytes[7] == std::byte{0});
}

void replay_mutation(domain::Ledger& ledger, const WalRecord& record,
                     std::vector<domain::AccountId>& accounts, domain::Limits limits,
                     std::uint64_t offset) {
    domain::Mutation mutation{};
    domain::Status recorded{};
    std::optional<domain::AccountId> applied_create;
    if (const auto* create = std::get_if<WalCreate>(&record.payload)) {
        mutation = {create->request_id, domain::CreateAccount{create->account_id}};
        recorded = replay_outcome(create->outcome, offset);
        if (recorded == domain::Status::applied) {
            applied_create = create->account_id;
        }
    } else if (const auto* transfer = std::get_if<WalTransfer>(&record.payload)) {
        mutation = {transfer->request_id,
                    domain::Transfer{transfer->from, transfer->to, transfer->amount}};
        recorded = replay_outcome(transfer->outcome, offset);
    } else {
        throw RecoveryError(offset, RecoveryFailure::unexpected_genesis);
    }

    // Capacity is operational, never an accepted persisted decision. Let the
    // domain check duplicate identity and recompute the prior-state decision,
    // including business rejections. Never infer outcome from the WAL alone.
    if (ledger.classify(mutation).status == domain::Status::capacity) {
        throw RecoveryError(offset, RecoveryFailure::capacity_exceeded);
    }
    if (!ledger.replay(mutation, record.sequence, recorded)) {
        throw RecoveryError(offset, RecoveryFailure::replay_mismatch);
    }

    // Track only actual applied account creations (plus treasury). The domain
    // owns uniqueness; the independent final checked sum includes exactly the
    // created accounts. A failed allocation never publishes this local state.
    if (applied_create) {
        if (accounts.size() >= limits.max_accounts) {
            throw RecoveryError(offset, RecoveryFailure::invariant_mismatch);
        }
        accounts.push_back(*applied_create);
    }
}

void verify_invariants(const domain::Ledger& ledger,
                       const std::vector<domain::AccountId>& accounts,
                       domain::Amount supply, std::uint64_t sequence,
                       domain::Limits limits, std::uint64_t offset) {
    const auto info = ledger.info();
    if (info.supply != supply || info.sequence != sequence ||
        info.account_count != accounts.size() || info.mutation_count != sequence ||
        info.account_count > limits.max_accounts || info.mutation_count > limits.max_mutations) {
        throw RecoveryError(offset, RecoveryFailure::invariant_mismatch);
    }

    domain::Amount sum = 0;
    for (const auto id : accounts) {
        const auto balance = ledger.balance(id);
        if (!balance) {
            throw RecoveryError(offset, RecoveryFailure::invariant_mismatch);
        }
        const auto next = domain::checked_add(sum, *balance);
        if (!next) {
            throw RecoveryError(offset, RecoveryFailure::invariant_mismatch);
        }
        sum = *next;
    }
    if (sum != supply) {
        throw RecoveryError(offset, RecoveryFailure::invariant_mismatch);
    }
}

void prove_eof(Journal& journal, std::uint64_t scanned_size) {
    // The native adapter bounds offset + length at INT64_MAX. A maximal size
    // cannot safely be probed; fail closed rather than assert physical EOF.
    if (scanned_size == wal_max_value) {
        throw RecoveryError(scanned_size, RecoveryFailure::eof_unprovable);
    }
    std::array<std::byte, 1> next{};
    const auto probe = journal.read_exact(scanned_size, next);
    if (probe.bytes_read != 0 || !probe.eof) {
        throw RecoveryError(scanned_size, RecoveryFailure::snapshot_changed);
    }
    if (journal.size() != scanned_size) {
        throw RecoveryError(scanned_size, RecoveryFailure::snapshot_changed);
    }
}

} // namespace

RecoveryError::RecoveryError(std::uint64_t offset, RecoveryFailure reason,
                             std::optional<WalCodecError> codec_error)
    : std::runtime_error(error_message(offset, reason, codec_error)),
      offset_(offset), reason_(reason), codec_error_(codec_error) {}

RecoveryResult RecoveryScanner::recover(Journal& journal, domain::Limits limits) {
    if (journal.state() != JournalState::recovery_required) {
        throw RecoveryError(0, RecoveryFailure::invalid_state);
    }
    if (limits.max_accounts == 0) {
        throw RecoveryError(0, RecoveryFailure::invalid_limits);
    }

    const auto scanned_size = journal.size();
    if (scanned_size == 0) {
        throw RecoveryError(0, RecoveryFailure::missing_genesis);
    }

    std::array<std::byte, wal_max_frame_size> buffer{};
    std::unique_ptr<domain::Ledger> ledger;
    std::vector<domain::AccountId> accounts;
    domain::Amount supply = 0;
    std::uint64_t valid_end = 0;
    std::uint64_t last_sequence = 0;
    bool torn_tail = false;

    while (valid_end < scanned_size) {
        if (ledger && last_sequence == wal_max_value) {
            throw RecoveryError(valid_end, RecoveryFailure::sequence_exhausted);
        }
        const auto expected = ledger ? last_sequence + 1U : 0U;
        const auto remaining = scanned_size - valid_end;
        const auto count = static_cast<std::size_t>(
            std::min<std::uint64_t>(remaining, wal_max_frame_size));
        const auto input = std::span{buffer}.first(count);
        const auto read = journal.read_exact(valid_end, input);
        // A short read before the snapshotted end is a size/I/O inconsistency,
        // never a repairable tail. Native exceptions are not caught here.
        if (read.bytes_read != count || read.eof) {
            // Journal enforces bytes_read <= requested count. Report the
            // actual short-read boundary, not a byte beyond the snapshot.
            throw RecoveryError(valid_end + read.bytes_read, RecoveryFailure::snapshot_changed);
        }

        const auto decoded = decode_wal_frame(input, expected);
        if (decoded.status == DecodeWalStatus::corrupt) {
            throw RecoveryError(valid_end, RecoveryFailure::corrupt_frame, decoded.error);
        }
        if (decoded.status == DecodeWalStatus::incomplete) {
            if (decoded.record || decoded.consumed != 0 || remaining >= wal_max_frame_size) {
                throw RecoveryError(valid_end, RecoveryFailure::codec_contract);
            }
            if (!ledger) {
                throw RecoveryError(valid_end, RecoveryFailure::incomplete_genesis, decoded.error);
            }
            if (known_genesis_prefix(input)) {
                throw RecoveryError(valid_end, RecoveryFailure::unexpected_genesis);
            }
            // Codec incomplete is only a prefix classification. Physical EOF
            // must still be independently proven before any truncation.
            torn_tail = true;
            break;
        }

        if (decoded.status != DecodeWalStatus::complete || !decoded.record ||
            decoded.error != WalCodecError::none || decoded.consumed == 0 ||
            decoded.consumed > count || decoded.consumed > remaining ||
            decoded.record->sequence != expected) {
            throw RecoveryError(valid_end, RecoveryFailure::codec_contract);
        }

        const auto& record = *decoded.record;
        if (!ledger) {
            const auto* genesis = std::get_if<WalGenesis>(&record.payload);
            if (!genesis || record.sequence != 0) {
                throw RecoveryError(valid_end, RecoveryFailure::unexpected_genesis);
            }
            supply = genesis->supply;
            ledger = std::make_unique<domain::Ledger>(supply, limits);
            accounts.push_back(domain::treasury_id);
        } else {
            replay_mutation(*ledger, record, accounts, limits, valid_end);
        }
        last_sequence = record.sequence;
        valid_end += decoded.consumed; // consumed checked <= scanned_size - valid_end
    }

    // No ready transition on a missing/incomplete genesis, even if a tail
    // appears to be a valid prefix. No scanning past corruption.
    if (!ledger) {
        throw RecoveryError(0, RecoveryFailure::missing_genesis);
    }
    verify_invariants(*ledger, accounts, supply, last_sequence, limits, valid_end);
    prove_eof(journal, scanned_size);

    // Allocate and fully construct the result before the sole ready gate.
    // The only operation after successful finish is a no-throw ownership move.
    static_assert(std::is_nothrow_move_constructible_v<RecoveryResult>);
    RecoveryResult result{std::move(ledger), scanned_size, valid_end, torn_tail};
    journal.finish_recovery(scanned_size, valid_end, last_sequence, torn_tail);
    return result;
}

} // namespace ledgerforge::storage
