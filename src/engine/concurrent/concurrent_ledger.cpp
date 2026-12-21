#include <ledgerforge/engine/concurrent_ledger.hpp>

#include <array>
#include <stdexcept>
#include <utility>

namespace ledgerforge::engine {
namespace {
using namespace std::chrono_literals;

void validate(const SerialLedger& serial, const ConcurrentLimits& limits) {
    if (serial.state() != SerialState::ready ||
        limits.max_group_jobs == 0 || limits.max_group_jobs > serial_max_group_jobs ||
        limits.max_group_jobs > limits.queue.max_in_flight ||
        limits.max_group_jobs > limits.queue.max_outstanding ||
        limits.max_group_jobs > serial.max_group_jobs() ||
        limits.max_group_wait < 0ms || limits.max_group_wait > 100ms) {
        throw std::invalid_argument("invalid concurrent ledger state or limits");
    }
    // AdmissionQueue separately validates queue capacities before thread start.
}
} // namespace

ConcurrentLedger::ConcurrentLedger(std::unique_ptr<SerialLedger> serial, ConcurrentLimits limits)
    : serial_(std::move(serial)), limits_(limits), queue_(limits.queue) {}

std::unique_ptr<ConcurrentLedger> ConcurrentLedger::start(
    std::unique_ptr<SerialLedger> serial, ConcurrentLimits limits) {
    if (!serial) throw std::invalid_argument("concurrent ledger requires sole serial owner");
    validate(*serial, limits);
    auto result = std::unique_ptr<ConcurrentLedger>(
        new ConcurrentLedger(std::move(serial), limits));
    // Last potentially throwing initialization step. If std::thread creation
    // fails, destruction closes the native owner without joining a thread.
    result->worker_ = std::thread([owner = result.get()] { owner->run(); });
    return result;
}

ConcurrentLedger::~ConcurrentLedger() noexcept {
    // No outside member calls may race destruction. The worker itself never
    // invokes a public shutdown or owns the runtime. In particular, even a
    // stalled native operation must be joined, not detached.
    (void)shutdown(StopMode::cancel_pending, 0ms);
}

Admission ConcurrentLedger::try_submit(domain::Mutation mutation) {
    if (state_.load() != RuntimeState::running) {
        return {domain::Status::unavailable, {}};
    }
    return queue_.try_submit(std::move(mutation));
}

template<class Validate, class Read>
auto ConcurrentLedger::read_locked(Validate&& validate, Read&& read) {
    std::unique_lock gate(state_gate_);
    if (state_.load() != RuntimeState::running) {
        throw std::logic_error("concurrent ledger is not running");
    }
    // Linearization with stop: an overlapping request_stop may change state
    // after this healthy gate check; this read then precedes the stop.
    // Ordinary invalid input is rejected before entering the fatal catch.
    std::forward<Validate>(validate)();
    try {
        if (!serial_) throw std::logic_error("concurrent ledger lost serial owner");
        return std::forward<Read>(read)(*serial_);
    } catch (...) {
        latch_failure_locked(std::current_exception());
        gate.unlock();
        cancel_after_failure();
        throw;
    }
}

AccountRead ConcurrentLedger::get_account(domain::AccountId account_id) {
    return read_locked([account_id] {
        if (account_id > domain::max_value) throw std::invalid_argument("invalid account ID");
    }, [account_id](const SerialLedger& serial) { return serial.get_account(account_id); });
}

OutcomeRead ConcurrentLedger::get_outcome(const domain::RequestId& request_id) {
    return read_locked([&request_id] {
        if (!domain::valid_request_id(request_id)) throw std::invalid_argument("invalid request ID");
    }, [&request_id](const SerialLedger& serial) { return serial.get_outcome(request_id); });
}

domain::LedgerInfo ConcurrentLedger::get_status() {
    return read_locked([] {}, [](const SerialLedger& serial) { return serial.get_status(); });
}

void ConcurrentLedger::request_stop(StopMode mode) noexcept {
    std::lock_guard stop(stop_mutex_);
    auto expected = RuntimeState::running;
    (void)state_.compare_exchange_strong(expected, RuntimeState::draining);
    if (state_.load() == RuntimeState::closed) return;
    if (mode == StopMode::cancel_pending) {
        cancelled_pending_ += queue_.close_and_cancel_pending();
    } else {
        queue_.close();
    }
}

void ConcurrentLedger::latch_failure_locked(std::exception_ptr error) noexcept {
    if (!worker_error_) worker_error_ = std::move(error);
    // request_stop's CAS cannot overwrite an existing poison.
    state_.store(RuntimeState::poisoned);
}

void ConcurrentLedger::cancel_after_failure() noexcept {
    std::lock_guard stop(stop_mutex_);
    cancelled_pending_ += queue_.close_and_cancel_pending();
}

void ConcurrentLedger::run() noexcept {
    // Fixed-size stack storage; no group-dependent allocation by the runtime.
    std::array<std::optional<AdmissionQueue::Lease>, serial_max_group_jobs> leases{};
    std::array<domain::Mutation, serial_max_group_jobs> mutations{};
    for (;;) {
        std::size_t count = 0;
        try {
            auto first = queue_.wait_pop(); // no lease held while waiting
            if (!first) break;
            leases[count].emplace(std::move(*first));
            ++count;
            const auto deadline = std::chrono::steady_clock::now() + limits_.max_group_wait;
            // Do not extend the deadline on each item or wait beyond in-flight
            // capacity. A zero wait harvests only immediately available jobs.
            while (count < limits_.max_group_jobs) {
                std::optional<AdmissionQueue::Lease> next;
                if (limits_.max_group_wait == 0ms) {
                    next = queue_.try_pop();
                } else {
                    if (std::chrono::steady_clock::now() >= deadline) break;
                    next = queue_.wait_pop_until(deadline);
                }
                if (!next) break;
                leases[count].emplace(std::move(*next));
                ++count;
            }
            for (std::size_t i = 0; i < count; ++i) {
                mutations[i] = leases[i]->mutation();
            }

            GroupResult result;
            {
                std::unique_lock gate(state_gate_);
                try {
                    const auto runtime = state_.load();
                    if ((runtime != RuntimeState::running && runtime != RuntimeState::draining) ||
                        !serial_) {
                        throw std::logic_error("concurrent ledger cannot execute leased group");
                    }
                    result = serial_->submit_group(
                        std::span<const domain::Mutation>(mutations).first(count));
                    if (result.size() != count) {
                        throw std::logic_error("serial group result count disagreement");
                    }
                } catch (...) {
                    // Poison visible before releasing the state gate, so no
                    // subsequent observer can see hidden or uncertain state.
                    latch_failure_locked(std::current_exception());
                    throw;
                }
            }

            // Successful publication to state is complete; futures are
            // resolved only after releasing the gate, in lease FIFO order.
            for (std::size_t i = 0; i < count; ++i) {
                if (!leases[i]->complete(result.view()[i])) {
                    throw std::logic_error("admission promise completion failed");
                }
                leases[i].reset();
            }
        } catch (...) {
            const auto error = std::current_exception();
            {
                // Also catch collection and promise failures. If some
                // responses were already delivered after sync, they remain
                // valid; unresolved leased work is unknown, never rollback.
                try {
                    std::unique_lock gate(state_gate_);
                    latch_failure_locked(error);
                } catch (...) {
                    // The gate could not be acquired; never race a reader
                    // on the shared exception_ptr. Keep the worker-only
                    // diagnostic for shutdown after join. A group failure
                    // was already latched before releasing its gate.
                    worker_lock_error_ = error;
                    state_.store(RuntimeState::poisoned);
                }
            }
            cancel_after_failure();
            for (std::size_t i = 0; i < count; ++i) {
                if (leases[i]) {
                    (void)leases[i]->abandon();
                    leases[i].reset();
                }
            }
            break;
        }
    }

    {
        std::lock_guard done(done_mutex_);
        done_ = true;
    }
    done_cv_.notify_all();
}

ShutdownReport ConcurrentLedger::shutdown(StopMode mode, std::chrono::milliseconds grace) {
    if (grace < 0ms || grace > 30s) {
        throw std::invalid_argument("invalid shutdown grace");
    }
    std::lock_guard shutdown(shutdown_mutex_);
    if (final_report_) return *final_report_;

    request_stop(mode);
    ShutdownReport report;
    if (worker_.joinable()) {
        {
            std::unique_lock done(done_mutex_);
            report.grace_expired = !done_cv_.wait_for(done, grace, [this] { return done_; });
        }
        if (report.grace_expired) request_stop(StopMode::cancel_pending);
        // No state/queue/stop/done mutex held here. No bounded native join
        // claim: grace only governs pending cancellation.
        worker_.join();
    }

    {
        std::unique_lock gate(state_gate_);
        report.poisoned = state_.load() == RuntimeState::poisoned;
        report.worker_error = worker_error_ ? worker_error_ : worker_lock_error_;
        try {
            serial_->close();
        } catch (...) {
            report.close_error = std::current_exception();
        }
        serial_.reset();
        // Synchronize with concurrent request_stop counting all cancellations.
        std::lock_guard stop(stop_mutex_);
        report.cancelled_pending = cancelled_pending_;
        state_.store(RuntimeState::closed);
    }
    final_report_ = report;
    return report;
}

} // namespace ledgerforge::engine
