#include "memory_runner.hpp"

#include <ledgerforge/transport/command_codec.hpp>
#include <ledgerforge/transport/line_reader.hpp>
#include <ledgerforge/transport/response_codec.hpp>

#include <string>
#include <type_traits>
#include <variant>

namespace ledgerforge::memory_cli {
namespace {

using namespace transport;

void report(std::ostream& errors, const char* message) noexcept {
    try {
        errors << "ledgerctl_memory: " << message << '\n';
        errors.flush();
    } catch (...) {
        // Diagnostic failure must not turn a failed run into success.
    }
}

bool write_memory_result(std::ostream& output, const std::string& result) {
    // Construct the entire marked response before writing any stdout bytes.
    // A write/flush failure may still mean partial delivery; stop processing
    // immediately and do not infer rollback of the in-memory decision.
    std::string envelope = "{\"mode\":\"memory\",\"durable\":false,\"result\":";
    envelope += result;
    envelope += "}\n";
    output.write(envelope.data(), static_cast<std::streamsize>(envelope.size()));
    output.flush();
    return static_cast<bool>(output);
}

std::string execute(domain::Ledger& ledger, const Command& command) {
    return std::visit([&](const auto& operation) -> std::string {
        using T = std::decay_t<decltype(operation)>;
        if constexpr (std::is_same_v<T, domain::Mutation>) {
            const auto prepared = ledger.prepare(operation);
            if (prepared.decision.needs_record) {
                ledger.apply(prepared);
            }
            // This inner DTO mirrors v1 for demonstration, but the outer
            // response explicitly denies durability; no journal exists.
            return encode_mutation_response(operation.request_id, prepared.decision);
        } else if constexpr (std::is_same_v<T, GetAccount>) {
            return encode_account_response(operation.account_id,
                                           ledger.balance(operation.account_id),
                                           ledger.info().sequence);
        } else if constexpr (std::is_same_v<T, GetOutcome>) {
            return encode_outcome_response(operation.request_id,
                                           ledger.outcome(operation.request_id),
                                           ledger.info().sequence);
        } else {
            static_assert(std::is_same_v<T, GetStatus>);
            return encode_status_response(ledger.info());
        }
    }, command);
}

} // namespace

int run_memory(std::istream& input, std::ostream& output, std::ostream& errors,
               domain::Amount supply) noexcept {
    try {
        domain::Ledger ledger(supply);
        LineReader reader;
        for (;;) {
            // If stdout is already unavailable, do not consume or execute a
            // command. It may also fail later during a response; stop then.
            if (!output) {
                report(errors, "stdout unavailable");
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
                    result = execute(ledger, *decoded.command);
                } else {
                    result = encode_error(decoded.status);
                }
            }
            if (!write_memory_result(output, result)) {
                report(errors, "stdout write or flush failed; stopping");
                return 1;
            }
        }
    } catch (...) {
        // May be an allocation, serialization, or stream exception. Do not
        // continue or claim a rollback/result for a partially executed input.
        report(errors, "internal or stream failure; stopping");
        return 1;
    }
}

} // namespace ledgerforge::memory_cli
