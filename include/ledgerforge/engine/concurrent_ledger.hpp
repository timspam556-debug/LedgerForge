#pragma once

#include <ledgerforge/engine/admission_queue.hpp>
#include <ledgerforge/engine/serial_ledger.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <exception>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <thread>

namespace ledgerforge::engine {

enum class RuntimeState { running, draining, poisoned, closed };
enum class StopMode { drain, cancel_pending };

struct ConcurrentLimits {
    QueueLimits queue{};
    std::size_t max_group_jobs = 64;
    std::chrono::milliseconds max_group_wait{2};
};

struct ShutdownReport {
    bool poisoned{};
    bool grace_expired{};
    std::size_t cancelled_pending{};
    std::exception_ptr worker_error{}; // first fatal runtime failure (worker or read)
    std::exception_ptr close_error{};
};

// Owns the sole ready SerialLedger and exactly one worker. Admission does
// not wait on the writer's state or I/O gate. The caller must quiesce all
// public member calls before destroying this object.
class ConcurrentLedger final {
public:
    // Consumes the caller's sole ownership; on failure the owner is destroyed
    // and no half-started runtime escapes. Use native initialized/recovered
    // SerialLedger; no raw journal or mutable domain escape.
    [[nodiscard]] static std::unique_ptr<ConcurrentLedger> start(
        std::unique_ptr<SerialLedger> serial, ConcurrentLimits limits = {});
    ~ConcurrentLedger() noexcept;
    ConcurrentLedger(const ConcurrentLedger&) = delete;
    ConcurrentLedger& operator=(const ConcurrentLedger&) = delete;
    ConcurrentLedger(ConcurrentLedger&&) = delete;
    ConcurrentLedger& operator=(ConcurrentLedger&&) = delete;

    [[nodiscard]] Admission try_submit(domain::Mutation mutation);
    [[nodiscard]] RuntimeState state() const noexcept { return state_.load(); }
    [[nodiscard]] QueueStats queue_stats() const { return queue_.stats(); }

    // Running-only consistent snapshot. The same exclusive gate serializes
    // all access to SerialLedger, including exceptional invariant checks.
    // A read may observe the entire committed group before promises arrive,
    // but never its hidden pre-sync state. An ordinary invalid ID does not
    // poison the runtime.
    [[nodiscard]] AccountRead get_account(domain::AccountId account_id);
    [[nodiscard]] OutcomeRead get_outcome(const domain::RequestId& request_id);
    [[nodiscard]] domain::LedgerInfo get_status();

    // Reject new admissions, wake the writer. Jobs admitted in a racing
    // call before queue close either drain or receive explicit cancellation.
    // Already-dequeued leases are never cancelled_no_effect.
    void request_stop(StopMode mode = StopMode::drain) noexcept;

    // Serialized/idempotent. Grace [0,30s] bounds only the wait before
    // escalating to cancellation of queued work. An active native flush may
    // still block join indefinitely. No detach, implicit flush, or rollback.
    // Returned exception_ptrs retain exact worker/close failures.
    [[nodiscard]] ShutdownReport shutdown(
        StopMode mode = StopMode::drain,
        std::chrono::milliseconds grace = std::chrono::milliseconds{1000});

private:
    ConcurrentLedger(std::unique_ptr<SerialLedger> serial, ConcurrentLimits limits);
    void run() noexcept;
    void latch_failure_locked(std::exception_ptr error) noexcept;
    void cancel_after_failure() noexcept;
    template<class Validate, class Read>
    auto read_locked(Validate&& validate, Read&& read);


    // Serial state is only accessed under the gate after start; the worker
    // releases it after full group commit and before publishing promises.
    std::unique_ptr<SerialLedger> serial_;
    const ConcurrentLimits limits_;
    AdmissionQueue queue_;
    std::atomic<RuntimeState> state_{RuntimeState::running};
    mutable std::shared_mutex state_gate_;
    // First fatal runtime failure: read/write only with state_gate_ held.
    std::exception_ptr worker_error_;
    // Separate worker-only fallback if acquiring state_gate_ itself fails.
    // Observed only after join, never accessed by an active reader.
    std::exception_ptr worker_lock_error_;

    // No gate/queue lock is held while waiting for worker or joining.
    std::mutex stop_mutex_; // serializes queue close and cancellation count
    std::size_t cancelled_pending_ = 0;
    std::mutex done_mutex_;
    std::condition_variable done_cv_;
    bool done_ = false;
    std::mutex shutdown_mutex_;
    std::optional<ShutdownReport> final_report_;
    std::thread worker_;
};

} // namespace ledgerforge::engine
