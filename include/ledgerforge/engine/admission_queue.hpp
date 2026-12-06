#pragma once

#include <ledgerforge/domain/ledger.hpp>

#include <chrono>
#include <cstddef>
#include <future>
#include <memory>
#include <optional>
#include <utility>

namespace ledgerforge::engine {

// Admission success only reserves a slot. It does not imply acceptance by the
// ledger, a commit sequence, or durable effects.
enum class CompletionKind {
    response,             // Supplied by the coordinator, not the queue.
    cancelled_no_effect,  // Only for a job never handed to a writer.
    abandoned_unknown,    // The writer had ownership; outcome may be unknown.
};

struct Completion {
    CompletionKind kind;
    std::optional<domain::Decision> decision;
    bool operator==(const Completion&) const = default;
};

struct Admission {
    domain::Status status; // OK, BUSY, UNAVAILABLE, INVALID_REQUEST.
    std::future<Completion> result; // Valid only for OK.
};

struct QueueLimits {
    std::size_t max_queued = 1024;
    std::size_t max_in_flight = 64;
    std::size_t max_outstanding = 1024; // Combined queued and leased jobs.
};

inline constexpr std::size_t hard_max_outstanding = 65'536;
inline constexpr std::size_t hard_max_in_flight = 1'024;

struct QueueStats {
    std::size_t queued;
    std::size_t in_flight;
    std::size_t outstanding;
    bool accepting;
    bool operator==(const QueueStats&) const = default;
};

// Multiple producer, FIFO admission; designed for a single writer collecting
// a bounded group. Overload never waits for a slot (only the queue mutex).
// There is no thread, ledger state, network, or durability policy here.
class AdmissionQueue {
private:
    struct Job {
        explicit Job(domain::Mutation value) : mutation(std::move(value)) {}
        domain::Mutation mutation;
        std::promise<Completion> promise;
    };

    struct State;

public:
    // The writer's unique ownership ticket. Queued and leased jobs both
    // retain a reservation, even if the submitting caller drops its future.
    // The lease owns its mutation; no borrowed reference may outlive it.
    class Lease {
    public:
        Lease(Lease&& other) noexcept;
        Lease& operator=(Lease&& other) noexcept;
        Lease(const Lease&) = delete;
        Lease& operator=(const Lease&) = delete;
        ~Lease();

        [[nodiscard]] explicit operator bool() const noexcept;
        [[nodiscard]] const domain::Mutation& mutation() const;

        // Only a coordinator with a verified response (after its required
        // barrier) can supply that decision. Queue cannot certify durability.
        // Returns false if ownership was already surrendered. Unexpected
        // promise failure also returns false; future exceptions are unknown.
        bool complete(domain::Decision response) noexcept;
        bool abandon() noexcept;

    private:
        friend class AdmissionQueue;
        Lease(std::shared_ptr<State> state, Job&& job) noexcept;
        bool resolve(Completion completion) noexcept;

        std::shared_ptr<State> state_;
        std::optional<Job> job_;
    };

    // Invalid limits (zero, sublimits > combined maximum, hard limit exceeded)
    // throw invalid_argument. A fixed-size ring is allocated up front.
    explicit AdmissionQueue(QueueLimits limits = {});
    AdmissionQueue(const AdmissionQueue&) = delete;
    AdmissionQueue& operator=(const AdmissionQueue&) = delete;
    AdmissionQueue(AdmissionQueue&&) = delete;
    AdmissionQueue& operator=(AdmissionQueue&&) = delete;

    // Owner must close and join concurrent member calls before destruction.
    // Destructor cancels queued jobs, but does not touch handed-out leases.
    // Shared state permits an outstanding lease to finish after queue death.
    ~AdmissionQueue();

    [[nodiscard]] Admission try_submit(domain::Mutation mutation);
    [[nodiscard]] std::optional<Lease> try_pop();
    [[nodiscard]] std::optional<Lease> wait_pop();
    [[nodiscard]] std::optional<Lease>
        wait_pop_until(std::chrono::steady_clock::time_point deadline);

    // Nonblocking close: reject new admissions, wake waiters, retain FIFO drain.
    // Pop returns empty when closed and no queued jobs remain; existing leases
    // still require completion. An active lease never becomes cancelled.
    void close() noexcept;

    // Escalate closing to cancellation of all never-dequeued jobs. Each gets
    // explicit no-effect completion; lease results remain the writer's duty.
    [[nodiscard]] std::size_t close_and_cancel_pending() noexcept;
    [[nodiscard]] QueueStats stats() const;

private:
    [[nodiscard]] static std::optional<Lease>
        pop_locked(const std::shared_ptr<State>& state) noexcept;

    std::shared_ptr<State> state_;
};

} // namespace ledgerforge::engine
