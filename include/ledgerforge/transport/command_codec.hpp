#pragma once

#include <ledgerforge/domain/ledger.hpp>

#include <cstddef>
#include <optional>
#include <string_view>
#include <variant>

namespace ledgerforge::transport {

inline constexpr std::size_t command_max_bytes = 8U * 1024U;

struct GetAccount {
    domain::AccountId account_id;
    bool operator==(const GetAccount&) const = default;
};

struct GetOutcome {
    domain::RequestId request_id;
    bool operator==(const GetOutcome&) const = default;
};

struct GetStatus {
    bool operator==(const GetStatus&) const = default;
};

using Command = std::variant<domain::Mutation, GetAccount, GetOutcome, GetStatus>;

struct DecodeResult {
    domain::Status status; // OK, INVALID_REQUEST, UNSUPPORTED_VERSION.
    std::optional<Command> command; // Present exactly for OK.
};

// Decode one bounded, complete JSON document, before ledger admission.
// CLI LF framing / HTTP body limits are the host's responsibility; both can
// use command_max_bytes, and oversize is INVALID_REQUEST at this codec layer.
// Accept JSON whitespace; no raw or decoded NUL, BOM, duplicate decoded keys,
// nested arrays/objects, fractional/exponent or out-of-range numeric tokens.
// Version integers must fit signed int64 or unsigned uint64. Once a complete,
// structurally valid object has an integer v != 1, return UNSUPPORTED_VERSION
// before applying v1-specific field/op rules. Resource allocation failures
// propagate (the host treats them as unavailability), not as malformed input.
[[nodiscard]] DecodeResult decode_command(std::string_view input);

} // namespace ledgerforge::transport
