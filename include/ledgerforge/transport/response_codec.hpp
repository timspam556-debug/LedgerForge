#pragma once

#include <ledgerforge/domain/ledger.hpp>

#include <optional>
#include <string>

namespace ledgerforge::transport {

// Pure serialization of protocol v1 responses. No I/O, ledger access, or
// durability assertion: the caller must provide only authorized, committed
// outcomes. Inconsistent internal DTOs throw std::invalid_argument; they are
// programmer errors, not an instruction to fabricate a client response.
// A fresh terminal Decision can retain its domain needs_record flag or have
// it normalized to false by the coordinator after commit; the flag is not a
// wire field or durability indicator. Replayed decisions never need a record.
[[nodiscard]] std::string encode_error(domain::Status status);
[[nodiscard]] std::string encode_mutation_response(
    const domain::RequestId& request_id, const domain::Decision& decision);
[[nodiscard]] std::string encode_account_response(
    domain::AccountId account_id, std::optional<domain::Amount> balance,
    domain::CommitSeq observed_seq);
[[nodiscard]] std::string encode_outcome_response(
    const domain::RequestId& request_id, const std::optional<domain::Receipt>& receipt,
    domain::CommitSeq observed_seq);
[[nodiscard]] std::string encode_status_response(const domain::LedgerInfo& info);

} // namespace ledgerforge::transport
