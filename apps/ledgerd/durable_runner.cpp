#include "durable_runner.hpp"

#include <ledgerforge/transport/command_codec.hpp>
#include <ledgerforge/transport/line_reader.hpp>
#include <ledgerforge/transport/response_codec.hpp>
#include <iostream>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <variant>

namespace ledgerforge::durable_cli {
namespace {
using namespace transport;

void report(std::ostream& errors, const char* message) noexcept {
    try {
        errors << "ledgerd: " << message << '\n';
        errors.flush();
    } catch (...) {
        // A diagnostic failure cannot turn a failed run into success.
    }
}

std::string execute(engine::SerialLedger& ledger, const Command& command) {
    return std::visit([&](const auto& operation) -> std::string {
        using T = std::decay_t<decltype(operation)>;
        if constexpr (std::is_same_v<T, domain::Mutation>) {
            const auto decision = ledger.submit(operation);
            if (decision.needs_record) {
                throw std::logic_error("serial coordinator returned uncommitted decision");
            }
            return encode_mutation_response(operation.request_id, decision);
        } else if constexpr (std::is_same_v<T, GetAccount>) {
            const auto read = ledger.get_account(operation.account_id);
            return encode_account_response(read.account_id, read.balance, read.observed_seq);
        } else if constexpr (std::is_same_v<T, GetOutcome>) {
            const auto read = ledger.get_outcome(operation.request_id);
            return encode_outcome_response(read.request_id, read.receipt, read.observed_seq);
        } else {
            static_assert(std::is_same_v<T, GetStatus>);
            return encode_status_response(ledger.get_status());
        }
    }, command);
}
} // namespace

int run_durable(std::istream& input, std::ostream& output, std::ostream& errors,
                engine::SerialLedger& ledger) noexcept {
    bool mutation_attempted = false;
    try {
        if (ledger.state() != engine::SerialState::ready) {
            report(errors, "ledger not ready; no commands accepted");
            return 1;
        }
        LineReader reader;
        for (;;) {
            mutation_attempted = false;
            if (!output) {
                report(errors, "stdout unavailable; no further commands executed");
                return 1;
            }
            const auto frame = reader.next(input);
            switch (frame.kind) {
            case LineKind::clean_eof:
                return 0;
            case LineKind::partial_eof:
                report(errors, "incomplete LF frame at EOF; command not executed");
                return 1;
            case LineKind::io_error:
                report(errors, "stdin read failed; incomplete command not executed");
                return 1;
            case LineKind::line:
            case LineKind::oversized:
                break;
            }
            std::string result;
            if (frame.kind == LineKind::oversized) {
                result = encode_error(domain::Status::invalid_request);
            } else {
                const auto decoded = decode_command(frame.payload);
                if (decoded.command) {
                    mutation_attempted = std::holds_alternative<domain::Mutation>(*decoded.command);
                    result = execute(ledger, *decoded.command);
                } else {
                    result = encode_error(decoded.status);
                }
            }
            // Build the full bare v1 line before any write, only after the
            // real coordinator has returned. Delivery can still fail after
            // commitment; do not emit a substitute response or continue.
            result.push_back('\n');
            output.write(result.data(), static_cast<std::streamsize>(result.size()));
            output.flush();
            if (!output) {
                throw std::ios_base::failure("stdout write or flush failed");
            }
        }
    } catch (...) {
        if (mutation_attempted) {
            report(errors, "command or response failed; outcome may have committed; "
                           "stop and reopen, query or retry the same request ID and payload");
        } else {
            report(errors, "command processing or stream failed; stopping");
        }
        return 1;
    }
}
} // namespace ledgerforge::durable_cli
