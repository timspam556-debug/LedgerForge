#include <ledgerforge/domain/ledger.hpp>

#include <stdexcept>

namespace ledgerforge::domain {
namespace {
constexpr int hex_digit(char c) noexcept {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    return -1;
}

Decision nonterminal(Status status) noexcept {
    return Decision{status, std::nullopt, false, false};
}
} // namespace

std::string_view status_name(Status status) noexcept {
    switch (status) {
    case Status::applied: return "APPLIED";
    case Status::account_exists: return "ACCOUNT_EXISTS";
    case Status::account_not_found: return "ACCOUNT_NOT_FOUND";
    case Status::insufficient_funds: return "INSUFFICIENT_FUNDS";
    case Status::balance_overflow: return "BALANCE_OVERFLOW";
    case Status::id_conflict: return "ID_CONFLICT";
    case Status::invalid_request: return "INVALID_REQUEST";
    case Status::busy: return "BUSY";
    case Status::capacity: return "CAPACITY";
    case Status::unavailable: return "UNAVAILABLE";
    case Status::unsupported_version: return "UNSUPPORTED_VERSION";
    case Status::ok: return "OK";
    case Status::not_found: return "NOT_FOUND";
    }
    return "UNKNOWN";
}

bool valid_request_id(const RequestId& id) noexcept {
    for (const auto value : id) {
        if (value != std::byte{0}) {
            return true;
        }
    }
    return false;
}

std::optional<RequestId> parse_request_id(std::string_view text) noexcept {
    if (text.size() != 32) {
        return std::nullopt;
    }
    RequestId id{};
    for (std::size_t i = 0; i < id.size(); ++i) {
        const int hi = hex_digit(text[2 * i]);
        const int lo = hex_digit(text[2 * i + 1]);
        if (hi < 0 || lo < 0) {
            return std::nullopt;
        }
        id[i] = static_cast<std::byte>(hi * 16 + lo);
    }
    if (!valid_request_id(id)) {
        return std::nullopt;
    }
    return id;
}

std::string format_request_id(const RequestId& id) {
    constexpr std::string_view hex = "0123456789abcdef";
    std::string result(32, '0');
    for (std::size_t i = 0; i < id.size(); ++i) {
        const auto value = std::to_integer<unsigned int>(id[i]);
        result[2 * i] = hex[value >> 4U];
        result[2 * i + 1] = hex[value & 0xFU];
    }
    return result;
}

std::optional<std::uint64_t> parse_decimal(std::string_view text) noexcept {
    if (text.empty() || (text.size() > 1 && text.front() == '0') ||
        text.size() > 19) {
        return std::nullopt;
    }
    std::uint64_t value = 0;
    for (const char c : text) {
        if (c < '0' || c > '9') {
            return std::nullopt;
        }
        const auto digit = static_cast<std::uint64_t>(c - '0');
        if (value > (max_value - digit) / 10U) {
            return std::nullopt;
        }
        value = value * 10U + digit;
    }
    return value;
}

bool valid_mutation(const Mutation& mutation) noexcept {
    if (!valid_request_id(mutation.request_id)) {
        return false;
    }
    if (const auto* create = std::get_if<CreateAccount>(&mutation.payload)) {
        return create->account_id != treasury_id && create->account_id <= max_value;
    }
    if (const auto* transfer = std::get_if<Transfer>(&mutation.payload)) {
        return transfer->from <= max_value && transfer->to <= max_value &&
               transfer->from != transfer->to && transfer->amount != 0 &&
               transfer->amount <= max_value;
    }
    return false;
}

Ledger::Ledger(Amount supply, Limits limits)
    : supply_(supply), limits_(limits) {
    if (supply == 0 || supply > max_value || limits.max_accounts == 0) {
        throw std::invalid_argument("invalid genesis supply or account capacity");
    }
    accounts_.emplace(treasury_id, supply);
}

std::size_t Ledger::RequestIdHash::operator()(const RequestId& id) const noexcept {
    // FNV-1a, unkeyed; demo synthetic identifiers only.
    std::uint64_t hash = 14695981039346656037ULL;
    for (const auto value : id) {
        hash ^= std::to_integer<std::uint64_t>(value);
        hash *= 1099511628211ULL;
    }
    return static_cast<std::size_t>(hash);
}

LedgerInfo Ledger::info() const noexcept {
    return LedgerInfo{supply_, sequence_, accounts_.size(), receipts_.size()};
}

std::optional<Amount> Ledger::balance(AccountId id) const noexcept {
    const auto it = accounts_.find(id);
    return it != accounts_.end() ? std::optional<Amount>{it->second} : std::nullopt;
}

std::optional<Receipt> Ledger::outcome(const RequestId& id) const noexcept {
    const auto it = receipts_.find(id);
    return it != receipts_.end() ? std::optional<Receipt>{it->second} : std::nullopt;
}

Decision Ledger::classify(const Mutation& mutation) const noexcept {
    // Malformed inputs have no durable identity, even if ID is already known.
    if (!valid_mutation(mutation)) {
        return nonterminal(Status::invalid_request);
    }

    const auto existing = receipts_.find(mutation.request_id);
    if (existing != receipts_.end()) {
        const auto& receipt = existing->second;
        if (receipt.mutation == mutation) {
            return Decision{receipt.status, receipt.sequence, true, false};
        }
        return Decision{Status::id_conflict, receipt.sequence, false, false};
    }
    // Only fresh terminal outcomes need a record, so replay/conflict must not
    // be shadowed by exhausted capacity. Unsigned sequence does not wrap.
    if (receipts_.size() >= limits_.max_mutations || sequence_ >= max_value) {
        return nonterminal(Status::capacity);
    }

    Status status = Status::applied;
    if (const auto* create = std::get_if<CreateAccount>(&mutation.payload)) {
        if (accounts_.contains(create->account_id)) {
            status = Status::account_exists;
        } else if (accounts_.size() >= limits_.max_accounts) {
            return nonterminal(Status::capacity);
        }
    } else {
        const auto& transfer = std::get<Transfer>(mutation.payload);
        const auto source = accounts_.find(transfer.from);
        const auto dest = accounts_.find(transfer.to);
        if (source == accounts_.end() || dest == accounts_.end()) {
            status = Status::account_not_found;
        } else if (source->second < transfer.amount) {
            status = Status::insufficient_funds;
        } else if (!checked_add(dest->second, transfer.amount)) {
            // Impossible for a correct fixed-supply ledger, but fail defensively.
            status = Status::balance_overflow;
        }
    }
    return Decision{status, sequence_ + 1, false, true};
}

PreparedMutation Ledger::prepare(const Mutation& mutation) const noexcept {
    return PreparedMutation{mutation, classify(mutation)};
}

void Ledger::apply(const PreparedMutation& prepared) {
    const auto& mutation = prepared.mutation;
    const auto& decision = prepared.decision;
    if (!decision.needs_record || decision != classify(mutation) ||
        !decision.sequence || !is_durable_outcome(decision.status)) {
        throw std::logic_error("apply requires a fresh, matching terminal decision");
    }

    const auto sequence = *decision.sequence;
    const bool applied = decision.status == Status::applied;
    const auto* create = std::get_if<CreateAccount>(&mutation.payload);
    const auto* transfer = std::get_if<Transfer>(&mutation.payload);
    // Gather all transfer effects before allocating/inserting the receipt.
    auto source = accounts_.end();
    auto dest = accounts_.end();
    Amount new_source = 0;
    Amount new_dest = 0;
    if (applied && transfer != nullptr) {
        source = accounts_.find(transfer->from);
        dest = accounts_.find(transfer->to);
        // Reclassification ensures valid iterators, distinct endpoints and arithmetic.
        new_source = source->second - transfer->amount;
        new_dest = *checked_add(dest->second, transfer->amount);
    }

    auto [record, inserted] = receipts_.emplace(
        mutation.request_id, Receipt{mutation, decision.status, sequence});
    if (!inserted) {
        throw std::logic_error("duplicate request on apply");
    }
    if (applied && create != nullptr) {
        try {
            if (!accounts_.emplace(create->account_id, 0).second) {
                throw std::logic_error("duplicate account on apply");
            }
        } catch (...) {
            // unordered_map erase(iterator) does not allocate/throw. Do not
            // expose handles into either map: bucket layout is not domain state.
            receipts_.erase(record);
            throw;
        }
    } else if (applied && transfer != nullptr) {
        // Receipt insertion was the only potentially failing operation.
        source->second = new_source;
        dest->second = new_dest;
    }
    sequence_ = sequence;
}

bool Ledger::replay(const Mutation& mutation, CommitSeq sequence, Status recorded) {
    const auto prepared = prepare(mutation);
    const auto& decision = prepared.decision;
    if (!decision.needs_record || !decision.sequence ||
        *decision.sequence != sequence || decision.status != recorded ||
        !is_durable_outcome(recorded)) {
        return false;
    }
    apply(prepared);
    return true;
}

} // namespace ledgerforge::domain
