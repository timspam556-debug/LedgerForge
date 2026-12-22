#include <ledgerforge/transport/http_command.hpp>

#include <future>
#include <stdexcept>

namespace ledgerforge::transport {
namespace {
using domain::Status;
using engine::RuntimeState;

bool transient(Status status) noexcept {
    switch (status) {
    case Status::invalid_request:
    case Status::busy:
    case Status::capacity:
    case Status::unavailable:
    case Status::unsupported_version: return true;
    default: return false;
    }
}

bool valid_terminal(const domain::Mutation& mutation, const domain::Decision& decision) noexcept {
    if (!decision.sequence || *decision.sequence == 0 ||
        *decision.sequence > domain::max_value || decision.needs_record)
        return false;
    if (decision.status == Status::id_conflict) return !decision.replayed;
    if (decision.status == Status::applied) return true;
    if (std::holds_alternative<domain::CreateAccount>(mutation.payload))
        return decision.status == Status::account_exists;
    return decision.status == Status::account_not_found ||
           decision.status == Status::insufficient_funds ||
           decision.status == Status::balance_overflow;
}
} // namespace

HttpEngineBridge::HttpEngineBridge(engine::ConcurrentLedger& runtime,
                                   std::chrono::milliseconds mutation_wait)
    : runtime_(runtime), mutation_wait_(mutation_wait) {
    using namespace std::chrono_literals;
    if (mutation_wait_ < 1ms || mutation_wait_ > 5000ms)
        throw std::invalid_argument("HTTP mutation wait must be in [1,5000] ms");
}

bool HttpEngineBridge::running_locked() const {
    if (fatal_.load()) throw std::logic_error("HTTP runtime bridge is fatal");
    switch (runtime_.state()) {
    case RuntimeState::running: return true;
    case RuntimeState::draining: return false;
    case RuntimeState::poisoned:
    case RuntimeState::closed: throw std::logic_error("HTTP runtime unavailable after failure/close");
    }
    throw std::logic_error("unknown runtime state");
}

void HttpEngineBridge::latch_fatal() noexcept {
    // All future bridge admissions observe the latch before submitting. If
    // another callback already owns the short gate, it precedes the latch.
    // The owner stops runtime admission and joins, never this callback.
    try {
        std::lock_guard lock(admission_gate_);
        fatal_.store(true);
    } catch (...) {
        fatal_.store(true);
    }
}

HttpReply HttpEngineBridge::handle(const Command& command) {
    try {
        if (const auto* mutation = std::get_if<domain::Mutation>(&command))
            return submit(*mutation);
        return read(command);
    } catch (...) {
        latch_fatal();
        // An exception is not a protocol refusal. LoopbackHttpServer turns
        // this into nonsemantic 500/connection closure and stops its listener.
        throw;
    }
}

HttpReply HttpEngineBridge::submit(const domain::Mutation& mutation) {
    engine::Admission admission{Status::unavailable, {}};
    {
        std::lock_guard lock(admission_gate_);
        if (!running_locked()) return Status::unavailable;
        // The runtime's nonblocking bounded queue is the admission point.
        admission = runtime_.try_submit(mutation);
    }
    if (admission.status != Status::ok) {
        if (admission.result.valid() ||
            (admission.status != Status::busy && admission.status != Status::unavailable &&
             admission.status != Status::invalid_request) ||
            runtime_.state() == RuntimeState::poisoned || runtime_.state() == RuntimeState::closed)
            throw std::logic_error("inconsistent or fatal runtime admission");
        return admission.status;
    }
    // A reserved job may already be leased or committed before the wait
    // returns. No cancellation/rollback inference from timeout or exception.
    if (!admission.result.valid() ||
        admission.result.wait_for(mutation_wait_) != std::future_status::ready)
        throw std::runtime_error("admitted HTTP mutation outcome unknown");
    const auto completion = admission.result.get();
    switch (completion.kind) {
    case engine::CompletionKind::cancelled_no_effect:
        if (completion.decision)
            throw std::logic_error("cancelled admission has an impossible decision");
        // Queue explicitly proves it was never handed to the writer.
        return Status::unavailable;
    case engine::CompletionKind::abandoned_unknown:
        throw std::runtime_error("admitted HTTP mutation abandoned with unknown outcome");
    case engine::CompletionKind::response:
        if (!completion.decision) throw std::logic_error("missing runtime response");
        break;
    default: throw std::logic_error("unknown completion kind");
    }
    const auto& decision = *completion.decision;
    if (transient(decision.status)) {
        if (decision.sequence || decision.replayed || decision.needs_record)
            throw std::logic_error("invalid runtime transient response");
        return decision.status;
    }
    if (!valid_terminal(mutation, decision))
        throw std::logic_error("invalid committed runtime response");
    // A verified terminal result is still known even if a different group
    // subsequently fails. Never infer rollback or replace it with a refusal.
    return decision;
}

HttpReply HttpEngineBridge::read(const Command& command) {
    // Validate typed IDs before catching the runtime's clean-stop refusal.
    if (const auto* get = std::get_if<GetAccount>(&command)) {
        if (get->account_id > domain::max_value) throw std::invalid_argument("invalid account ID");
    } else if (const auto* get = std::get_if<GetOutcome>(&command)) {
        if (!domain::valid_request_id(get->request_id)) throw std::invalid_argument("invalid request ID");
    } else if (!std::holds_alternative<GetStatus>(command)) {
        throw std::logic_error("unsupported read command");
    }
    {
        std::lock_guard lock(admission_gate_);
        if (!running_locked()) return Status::unavailable;
    }
    // The runtime serializes reads with the writer's unique state gate. It
    // may block behind active native sync; do not claim a bounded read wait.
    const auto read_runtime = [this](auto&& operation)
        -> std::optional<decltype(operation())> {
        try {
            return operation();
        } catch (const std::logic_error&) {
            // Only the runtime's own running-only gate may refuse a read
            // racing an explicit clean drain. Adapter validation is outside.
            if (runtime_.state() == RuntimeState::draining && !fatal_.load())
                return std::nullopt;
            throw;
        }
    };
    if (const auto* get = std::get_if<GetAccount>(&command)) {
        const auto response = read_runtime([&] { return runtime_.get_account(get->account_id); });
        if (!response) return Status::unavailable;
        if (response->account_id != get->account_id)
            throw std::logic_error("runtime account response ID mismatch");
        return HttpAccountReply{response->balance, response->observed_seq};
    }
    if (const auto* get = std::get_if<GetOutcome>(&command)) {
        const auto response = read_runtime([&] { return runtime_.get_outcome(get->request_id); });
        if (!response) return Status::unavailable;
        if (response->request_id != get->request_id)
            throw std::logic_error("runtime outcome response ID mismatch");
        return HttpOutcomeReply{response->receipt, response->observed_seq};
    }
    const auto response = read_runtime([&] { return runtime_.get_status(); });
    if (!response) return Status::unavailable;
    return *response;
}
} // namespace ledgerforge::transport
