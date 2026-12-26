#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <variant>

namespace ledgerforge::domain {

using AccountId = std::uint64_t;
using Amount = std::uint64_t;
using CommitSeq = std::uint64_t;
using RequestId = std::array<std::byte, 16>;

inline constexpr std::uint64_t max_value =
    static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
inline constexpr AccountId treasury_id = 0;

// The five terminal values match the v1 WAL outcome codes. Other values
// are transient/local responses and must never be serialized as WAL outcomes.
enum class Status : std::uint16_t {
    applied = 0,
    account_exists = 1,
    account_not_found = 2,
    insufficient_funds = 3,
    balance_overflow = 4,
    id_conflict = 5,
    invalid_request = 6,
    busy = 7,
    capacity = 8,
    unavailable = 9,
    unsupported_version = 10,
    ok = 11,
    not_found = 12,
};

[[nodiscard]] constexpr bool is_durable_outcome(Status status) noexcept {
    switch (status) {
    case Status::applied:
    case Status::account_exists:
    case Status::account_not_found:
    case Status::insufficient_funds:
    case Status::balance_overflow:
        return true;
    default:
        return false;
    }
}

[[nodiscard]] std::string_view status_name(Status status) noexcept;
[[nodiscard]] bool valid_request_id(const RequestId& id) noexcept;
[[nodiscard]] std::optional<RequestId> parse_request_id(std::string_view text) noexcept;
[[nodiscard]] std::string format_request_id(const RequestId& id);
[[nodiscard]] std::optional<std::uint64_t> parse_decimal(std::string_view text) noexcept;
// Returns no value for either invalid input operand or an out-of-range sum.
[[nodiscard]] constexpr std::optional<Amount> checked_add(Amount a, Amount b) noexcept {
    if (a > max_value || b > max_value || b > max_value - a) {
        return std::nullopt;
    }
    return a + b;
}

struct CreateAccount {
    AccountId account_id;
    bool operator==(const CreateAccount&) const = default;
};

struct Transfer {
    AccountId from;
    AccountId to;
    Amount amount;
    bool operator==(const Transfer&) const = default;
};

struct Mutation {
    RequestId request_id;
    std::variant<CreateAccount, Transfer> payload;
    bool operator==(const Mutation&) const = default;
};

[[nodiscard]] bool valid_mutation(const Mutation& mutation) noexcept;

struct Limits {
    std::size_t max_accounts = 100'000; // Includes treasury.
    std::size_t max_mutations = 1'000'000; // Unique terminal decisions, excludes genesis.
};

struct Decision {
    Status status;
    std::optional<CommitSeq> sequence;
    bool replayed = false;
    bool needs_record = false;
    bool operator==(const Decision&) const = default;
};

struct PreparedMutation {
    Mutation mutation;
    Decision decision;
};

struct Receipt {
    Mutation mutation;
    Status status;
    CommitSeq sequence;
    bool operator==(const Receipt&) const = default;
};

struct LedgerInfo {
    Amount supply;
    CommitSeq sequence;
    std::size_t account_count;
    std::size_t mutation_count;
    bool operator==(const LedgerInfo&) const = default;
};

// Pure in-memory deterministic domain. Caller owns synchronization and actual
// persistence. A returned sequence is a candidate until apply() or replay()
// succeeds; neither operation constitutes durable acknowledgement.
class Ledger {
public:
    explicit Ledger(Amount supply, Limits limits = {});
    Ledger(const Ledger&) = delete;
    Ledger& operator=(const Ledger&) = delete;

    [[nodiscard]] LedgerInfo info() const noexcept;
    [[nodiscard]] std::optional<Amount> balance(AccountId id) const noexcept;
    [[nodiscard]] std::optional<Receipt> outcome(const RequestId& id) const noexcept;

    // No mutation or allocation (only pure validation, lookups, arithmetic).
    [[nodiscard]] Decision classify(const Mutation& mutation) const noexcept;
    [[nodiscard]] PreparedMutation prepare(const Mutation& mutation) const noexcept;

    // Apply only a fresh terminal decision. Reclassifies to reject stale,
    // inconsistent, or non-record decisions before changing state. Throws
    // std::logic_error for invalid/stale decisions; allocation failures propagate.
    // Strong logical exception guarantee: no partial record/account/transfer.
    void apply(const PreparedMutation& prepared);

    // Recompute the decision against prior state; reject missing/duplicated
    // sequence, duplicate request IDs, malformed data, capacity and incorrect
    // recorded outcome. Returns false without state changes for any mismatch.
    // An allocation failure propagates, so recovery must fail closed.
    [[nodiscard]] bool replay(const Mutation& mutation, CommitSeq sequence, Status recorded);

private:
    struct RequestIdHash {
        [[nodiscard]] std::size_t operator()(const RequestId& id) const noexcept;
    };
    Amount supply_;
    Limits limits_;
    CommitSeq sequence_ = 0;
    std::unordered_map<AccountId, Amount> accounts_;
    std::unordered_map<RequestId, Receipt, RequestIdHash> receipts_;
};

} // namespace ledgerforge::domain
