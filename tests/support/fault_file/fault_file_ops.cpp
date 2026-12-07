#include "fault_file_ops.hpp"

#include <algorithm>
#include <limits>
#include <utility>

namespace ledgerforge::test_support {
namespace {

using namespace std::chrono_literals;
constexpr auto max_barrier_timeout = 30s;

void validate_timeout(std::chrono::milliseconds timeout) {
    if (timeout <= 0ms || timeout > max_barrier_timeout) {
        throw FaultScriptError("sync barrier timeout must be in (0, 30s]");
    }
}

bool valid_op(FileOp op) noexcept {
    switch (op) {
    case FileOp::read:
    case FileOp::write:
    case FileOp::size:
    case FileOp::truncate:
    case FileOp::sync:
    case FileOp::close:
        return true;
    }
    return false;
}

bool valid_effect(FaultEffect effect) noexcept {
    switch (effect) {
    case FaultEffect::before:
    case FaultEffect::after_prefix:
    case FaultEffect::after_full:
    case FaultEffect::pause_before_sync:
        return true;
    }
    return false;
}

template <class Fn>
decltype(auto) native_call(FaultTraceEvent& event, bool& script_unsatisfied, Fn&& fn) {
    try {
        return std::forward<Fn>(fn)();
    } catch (const std::system_error& error) {
        event.outcome = TraceOutcome::delegate_failure;
        if (event.scripted_effect) {
            script_unsatisfied = true;
        }
        event.error = error.code();
        throw; // Preserve the actual native exception and category/code.
    } catch (...) {
        event.outcome = TraceOutcome::delegate_failure;
        if (event.scripted_effect) {
            script_unsatisfied = true;
        }
        throw;
    }
}

} // namespace

SyncBarrier::SyncBarrier(std::chrono::milliseconds timeout) : timeout_(timeout) {
    validate_timeout(timeout_);
}

bool SyncBarrier::wait_until_arrived(std::chrono::milliseconds max_wait) {
    validate_timeout(max_wait);
    std::unique_lock lock(mutex_);
    cv_.wait_for(lock, max_wait, [this] {
        return arrived_ || result_ != Result::pending;
    });
    return arrived_;
}

void SyncBarrier::release() {
    std::lock_guard lock(mutex_);
    if (result_ == Result::pending) {
        result_ = Result::released;
        cv_.notify_all();
    }
}

void SyncBarrier::cancel() {
    std::lock_guard lock(mutex_);
    if (result_ == Result::pending) {
        result_ = Result::cancelled;
        cv_.notify_all();
    }
}

SyncBarrier::Result SyncBarrier::arrive_and_wait() {
    std::unique_lock lock(mutex_);
    if (arrived_) {
        return Result::reused;
    }
    arrived_ = true;
    cv_.notify_all();
    if (!cv_.wait_for(lock, timeout_, [this] {
            return result_ != Result::pending;
        })) {
        result_ = Result::timed_out;
        cv_.notify_all();
    }
    return result_;
}

FaultScriptState::FaultScriptState(std::span<const FaultStep> script,
                                   std::size_t trace_limit)
    : trace_limit_(trace_limit) {
    if (trace_limit == 0 || trace_limit > max_trace || script.size() > max_steps) {
        throw FaultScriptError("fault script or trace limit exceeds bound");
    }

    std::size_t last = 0;
    for (std::size_t i = 0; i < script.size(); ++i) {
        const auto& step = script[i];
        if (step.ordinal <= last || step.ordinal > trace_limit ||
            !valid_op(step.op) || !valid_effect(step.effect)) {
            throw FaultScriptError("invalid or unordered fault step");
        }
        last = step.ordinal;
        if (step.effect == FaultEffect::pause_before_sync) {
            if (step.op != FileOp::sync || step.prefix_bytes != 0 ||
                step.error || !step.barrier) {
                throw FaultScriptError("invalid sync pause step");
            }
            for (std::size_t j = 0; j < i; ++j) {
                if (script[j].barrier == step.barrier) {
                    throw FaultScriptError("sync barrier reused within script");
                }
            }
        } else {
            if (!step.error || step.barrier) {
                throw FaultScriptError("fault step requires nonzero error and no barrier");
            }
            if (step.effect == FaultEffect::after_prefix) {
                if ((step.op != FileOp::read && step.op != FileOp::write) ||
                    step.prefix_bytes == 0) {
                    throw FaultScriptError("prefix fault requires read or write and positive prefix");
                }
            } else if (step.prefix_bytes != 0) {
                throw FaultScriptError("non-prefix fault cannot specify prefix");
            }
        }
    }

    // Only construction allocates trace capacity. Every recorded call
    // consumes at most one preallocated slot, before any native effect.
    script_.assign(script.begin(), script.end());
    trace_.reserve(trace_limit_);
}

FaultFileOps::FaultFileOps(std::unique_ptr<storage::FileOps> delegate,
                           std::shared_ptr<FaultScriptState> state)
    : delegate_(std::move(delegate)), state_(std::move(state)) {
    if (!delegate_ || !state_ || state_->claimed_) {
        throw FaultScriptError("fault adapter requires unique delegate and unused state");
    }
    state_->claimed_ = true;
}

[[noreturn]] void FaultFileOps::mismatch(FaultTraceEvent& event,
                                          const char* message) const {
    state_->script_failed_ = true;
    event.outcome = TraceOutcome::script_mismatch;
    event.error = std::make_error_code(std::errc::invalid_argument);
    throw FaultScriptError(message);
}

[[noreturn]] void FaultFileOps::inject(FaultTraceEvent& event, std::error_code error) {
    event.outcome = TraceOutcome::injected_failure;
    event.error = error;
    throw std::system_error(error, "scripted file operation failure");
}

FaultFileOps::Call FaultFileOps::begin(FileOp op,
                                      std::optional<std::uint64_t> offset,
                                      std::optional<std::size_t> count) const {
    if (state_->trace_.size() >= state_->trace_limit_) {
        state_->trace_overflow_ = true;
        throw FaultScriptError("fault trace exhausted before native effect");
    }
    auto& event = state_->trace_.emplace_back();
    event.ordinal = state_->trace_.size();
    event.op = op;
    event.offset = offset;
    event.count = count;

    if (state_->script_failed_) {
        mismatch(event, "fault script already mismatched");
    }
    if (state_->next_step_ == state_->script_.size()) {
        return {event, nullptr};
    }
    const auto& step = state_->script_[state_->next_step_];
    if (step.ordinal > event.ordinal) {
        return {event, nullptr};
    }
    event.scripted_effect = step.effect;
    if (step.ordinal != event.ordinal || step.op != op) {
        mismatch(event, "fault script call ordinal or operation mismatch");
    }
    if (step.effect == FaultEffect::after_prefix) {
        if (!offset || !count || step.prefix_bytes >= *count) {
            mismatch(event, "programmed prefix must be strictly smaller than request");
        }
        // Slicing must never bypass the FileOps full request range contract.
        // Reject before invoking a shorter native request (which could
        // otherwise turn invalid input into apparent EOF or write bytes).
        constexpr auto max_offset = static_cast<std::uint64_t>(
            std::numeric_limits<std::int64_t>::max());
        if (*offset > max_offset || std::cmp_greater(*count, max_offset - *offset)) {
            state_->script_failed_ = true;
            event.outcome = TraceOutcome::script_mismatch;
            event.error = std::make_error_code(std::errc::value_too_large);
            throw std::out_of_range("fault prefix: original file range exceeds INT64_MAX");
        }
    }
    ++state_->next_step_;
    return {event, &step};
}

void FaultFileOps::before(Call call) const {
    if (!call.step) {
        return;
    }
    if (call.step->effect == FaultEffect::before) {
        if (call.event.count) {
            call.event.transferred = 0;
        }
        inject(call.event, call.step->error);
    }
    if (call.step->effect == FaultEffect::pause_before_sync) {
        SyncBarrier::Result result;
        try {
            result = call.step->barrier->arrive_and_wait();
        } catch (const std::system_error& error) {
            state_->script_failed_ = true;
            call.event.outcome = TraceOutcome::script_mismatch;
            call.event.error = error.code();
            throw;
        } catch (...) {
            state_->script_failed_ = true;
            call.event.outcome = TraceOutcome::script_mismatch;
            throw;
        }
        switch (result) {
        case SyncBarrier::Result::released:
            return;
        case SyncBarrier::Result::cancelled:
            inject(call.event, std::make_error_code(std::errc::operation_canceled));
        case SyncBarrier::Result::timed_out:
            inject(call.event, std::make_error_code(std::errc::timed_out));
        case SyncBarrier::Result::pending:
        case SyncBarrier::Result::reused:
            mismatch(call.event, "sync barrier already used or invalid");
        }
    }
}

void FaultFileOps::after(Call call) const {
    call.event.delegate_completed = true;
    if (call.step && (call.step->effect == FaultEffect::after_prefix ||
                      call.step->effect == FaultEffect::after_full)) {
        inject(call.event, call.step->error);
    }
    call.event.outcome = TraceOutcome::forwarded;
}

storage::ReadResult FaultFileOps::read_exact(std::uint64_t offset,
                                             std::span<std::byte> bytes) {
    auto call = begin(FileOp::read, offset, bytes.size());
    before(call);
    auto requested = bytes;
    if (call.step && call.step->effect == FaultEffect::after_prefix) {
        requested = bytes.first(call.step->prefix_bytes);
    }
    const auto result = native_call(call.event, state_->script_unsatisfied_, [&] {
        return delegate_->read_exact(offset, requested);
    });
    call.event.delegate_completed = true;
    call.event.transferred = result.bytes_read;
    call.event.eof = result.eof;

    if (call.step && (call.step->effect == FaultEffect::after_prefix ||
                      call.step->effect == FaultEffect::after_full)) {
        // If a real read did not reach the programmed prefix/full effect,
        // report the actual EOF (never manufacture an injected error or EOF).
        // A conforming FileOps fills the span or returns a proven short EOF.
        if (result.bytes_read > requested.size() ||
            result.eof != (result.bytes_read < requested.size())) {
            mismatch(call.event, "delegate returned invalid ReadResult");
        }
        if (result.eof) {
            state_->script_unsatisfied_ = true;
            call.event.outcome = TraceOutcome::native_short_read;
            return result;
        }
    }
    after(call);
    return result;
}

void FaultFileOps::write_all(std::uint64_t offset,
                             std::span<const std::byte> bytes) {
    auto call = begin(FileOp::write, offset, bytes.size());
    before(call);
    auto requested = bytes;
    if (call.step && call.step->effect == FaultEffect::after_prefix) {
        requested = bytes.first(call.step->prefix_bytes);
    }
    native_call(call.event, state_->script_unsatisfied_, [&] { delegate_->write_all(offset, requested); });
    call.event.transferred = requested.size();
    after(call); // Prefix faults always throw; success implies full input.
}

std::uint64_t FaultFileOps::size() const {
    auto call = begin(FileOp::size);
    before(call);
    const auto value = native_call(call.event, state_->script_unsatisfied_, [&] { return delegate_->size(); });
    call.event.size_result = value;
    after(call);
    return value;
}

void FaultFileOps::truncate(std::uint64_t new_size) {
    auto call = begin(FileOp::truncate, new_size);
    before(call);
    native_call(call.event, state_->script_unsatisfied_, [&] { delegate_->truncate(new_size); });
    after(call);
}

void FaultFileOps::sync() {
    auto call = begin(FileOp::sync);
    before(call);
    native_call(call.event, state_->script_unsatisfied_, [&] { delegate_->sync(); });
    after(call);
}

void FaultFileOps::close() {
    auto call = begin(FileOp::close);
    before(call);
    native_call(call.event, state_->script_unsatisfied_, [&] { delegate_->close(); });
    after(call);
}

} // namespace ledgerforge::test_support
