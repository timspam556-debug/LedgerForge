#pragma once

#include "ledgerforge/domain/ledger.hpp"
#include "ledgerforge/storage/journal.hpp"

#include <cstdint>
#include <memory>
#include <optional>
#include <stdexcept>

namespace ledgerforge::storage {

enum class RecoveryFailure {
    invalid_state,
    invalid_limits,
    missing_genesis,
    incomplete_genesis,
    unexpected_genesis,
    corrupt_frame,
    snapshot_changed,
    eof_unprovable,
    capacity_exceeded,
    replay_mismatch,
    invariant_mismatch,
    sequence_exhausted,
    codec_contract,
};

// Validation error, locating a frame start or scan boundary without including
// raw WAL bytes or request identifiers. Native Journal exceptions (including
// system_error and allocation failures) propagate unchanged.
class RecoveryError final : public std::runtime_error {
public:
    RecoveryError(std::uint64_t offset, RecoveryFailure reason,
                  std::optional<WalCodecError> codec_error = std::nullopt);
    [[nodiscard]] std::uint64_t offset() const noexcept { return offset_; }
    [[nodiscard]] RecoveryFailure reason() const noexcept { return reason_; }
    [[nodiscard]] std::optional<WalCodecError> codec_error() const noexcept {
        return codec_error_;
    }

private:
    std::uint64_t offset_;
    RecoveryFailure reason_;
    std::optional<WalCodecError> codec_error_;
};

struct RecoveryResult {
    std::unique_ptr<domain::Ledger> ledger;
    std::uint64_t scanned_size; // physical size before any verified tail repair
    std::uint64_t valid_end;    // end of fully validated records
    bool repaired_tail;
};

// Validate and replay one locked journal from its immutable genesis. Only a
// physically proven incomplete final frame after valid genesis can be removed.
// No returned ledger or ready journal until full validation and the private
// journal recovery completion barrier (including file/namespace sync) succeeds.
// The caller owns Journal for the entire scan, must not operate concurrently,
// and must close on any failure. Validation errors leave it non-ready; native
// Journal errors poison it. This is not a client acknowledgement mechanism.
class RecoveryScanner final {
public:
    [[nodiscard]] static RecoveryResult recover(Journal& journal,
                                                 domain::Limits limits = {});
};

} // namespace ledgerforge::storage
