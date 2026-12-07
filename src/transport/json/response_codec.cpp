#include <ledgerforge/transport/response_codec.hpp>
#include <nlohmann/json.hpp>

#include <stdexcept>
#include <string_view>
#include <utility>
#include <variant>

namespace ledgerforge::transport {
namespace {

using Json = nlohmann::ordered_json;
using domain::Status;

[[noreturn]] void malformed_response() {
    throw std::invalid_argument("invalid protocol v1 response DTO");
}

Json envelope(Status status) {
    Json result = Json::object();
    result["v"] = 1;
    result["status"] = domain::status_name(status);
    return result;
}

bool is_transient(Status status) noexcept {
    switch (status) {
    case Status::invalid_request:
    case Status::busy:
    case Status::capacity:
    case Status::unavailable:
    case Status::unsupported_version:
        return true;
    default:
        return false;
    }
}

bool valid_commit_seq(domain::CommitSeq seq) noexcept {
    return seq != 0 && seq <= domain::max_value;
}

bool valid_observed_seq(domain::CommitSeq seq) noexcept {
    return seq <= domain::max_value;
}

bool valid_receipt(const domain::Receipt& receipt) noexcept {
    if (!domain::valid_mutation(receipt.mutation) ||
        !domain::is_durable_outcome(receipt.status) ||
        !valid_commit_seq(receipt.sequence)) {
        return false;
    }
    if (receipt.status == Status::applied) {
        return true;
    }
    if (std::holds_alternative<domain::CreateAccount>(receipt.mutation.payload)) {
        return receipt.status == Status::account_exists;
    }
    return receipt.status == Status::account_not_found ||
           receipt.status == Status::insufficient_funds ||
           receipt.status == Status::balance_overflow;
}

} // namespace

std::string encode_error(domain::Status status) {
    if (!is_transient(status)) {
        malformed_response();
    }
    return envelope(status).dump();
}

std::string encode_mutation_response(
    const domain::RequestId& request_id, const domain::Decision& decision) {
    if (is_transient(decision.status)) {
        if (decision.sequence || decision.replayed || decision.needs_record) {
            malformed_response();
        }
        return encode_error(decision.status);
    }
    if (!domain::valid_request_id(request_id) || !decision.sequence ||
        !valid_commit_seq(*decision.sequence)) {
        malformed_response();
    }
    if (decision.status == Status::id_conflict) {
        if (decision.replayed || decision.needs_record) {
            malformed_response();
        }
        auto result = envelope(decision.status);
        result["request_id"] = domain::format_request_id(request_id);
        result["commit_seq"] = std::to_string(*decision.sequence);
        return result.dump();
    }
    if (!domain::is_durable_outcome(decision.status) ||
        (decision.replayed && decision.needs_record)) {
        malformed_response();
    }
    auto result = envelope(decision.status);
    result["request_id"] = domain::format_request_id(request_id);
    result["commit_seq"] = std::to_string(*decision.sequence);
    result["replayed"] = decision.replayed;
    return result.dump();
}

std::string encode_account_response(
    domain::AccountId account_id, std::optional<domain::Amount> balance,
    domain::CommitSeq observed_seq) {
    // Treasury is immutable, even when its balance is zero. At genesis
    // (observed sequence zero) it is the only account and holds the positive
    // initial supply. Distinguish an absent account from a present zero one.
    if (account_id > domain::max_value || !valid_observed_seq(observed_seq) ||
        (balance && *balance > domain::max_value) ||
        (account_id == domain::treasury_id && !balance) ||
        (observed_seq == 0 && balance &&
         (account_id != domain::treasury_id || *balance == 0))) {
        malformed_response();
    }
    auto result = envelope(balance ? Status::ok : Status::not_found);
    if (balance) {
        result["account_id"] = std::to_string(account_id);
        result["balance"] = std::to_string(*balance);
    }
    result["observed_seq"] = std::to_string(observed_seq);
    return result.dump();
}

std::string encode_outcome_response(
    const domain::RequestId& request_id, const std::optional<domain::Receipt>& receipt,
    domain::CommitSeq observed_seq) {
    if (!domain::valid_request_id(request_id) || !valid_observed_seq(observed_seq) ||
        (receipt && (receipt->mutation.request_id != request_id ||
                     !valid_receipt(*receipt) || receipt->sequence > observed_seq))) {
        malformed_response();
    }
    auto result = envelope(receipt ? Status::ok : Status::not_found);
    if (receipt) {
        result["request_id"] = domain::format_request_id(request_id);
        result["outcome"] = domain::status_name(receipt->status);
        result["commit_seq"] = std::to_string(receipt->sequence);
    }
    result["observed_seq"] = std::to_string(observed_seq);
    return result.dump();
}

std::string encode_status_response(const domain::LedgerInfo& info) {
    // Sequence denotes just unique terminal decisions, excluding genesis.
    // Treasury is always present; every other account needed a decision.
    if (info.supply == 0 || info.supply > domain::max_value ||
        !valid_observed_seq(info.sequence) || info.account_count == 0 ||
        std::cmp_greater(info.account_count, domain::max_value) ||
        !std::cmp_equal(info.mutation_count, info.sequence) ||
        std::cmp_greater(info.account_count - 1, info.sequence)) {
        malformed_response();
    }
    auto result = envelope(Status::ok);
    result["supply"] = std::to_string(info.supply);
    result["observed_seq"] = std::to_string(info.sequence);
    result["account_count"] = std::to_string(info.account_count);
    return result.dump();
}

} // namespace ledgerforge::transport
