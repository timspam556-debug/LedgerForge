#include <ledgerforge/engine/admission_queue.hpp>

#include <cassert>
#include <condition_variable>
#include <mutex>
#include <new>
#include <stdexcept>
#include <vector>

namespace ledgerforge::engine {

struct AdmissionQueue::State {
    explicit State(QueueLimits requested)
        : limits(requested), ring(requested.max_queued) {}

    [[nodiscard]] bool may_pop() const noexcept {
        return queued != 0 && in_flight < limits.max_in_flight;
    }

    [[nodiscard]] bool pop_ready() const noexcept {
        return may_pop() || (!accepting && queued == 0);
    }

    const QueueLimits limits;
    std::mutex mutex;
    std::condition_variable changed;
    std::vector<std::optional<Job>> ring;
    std::size_t head = 0;
    std::size_t queued = 0;
    std::size_t in_flight = 0;
    bool accepting = true;
};

namespace {
QueueLimits checked_limits(QueueLimits limits) {
    if (limits.max_queued == 0 || limits.max_in_flight == 0 ||
        limits.max_outstanding == 0 || limits.max_queued > limits.max_outstanding ||
        limits.max_in_flight > limits.max_outstanding ||
        limits.max_outstanding > hard_max_outstanding ||
        limits.max_in_flight > hard_max_in_flight) {
        throw std::invalid_argument("invalid admission queue limits");
    }
    return limits;
}

bool resolve_promise(std::promise<Completion>& promise, Completion result) noexcept {
    try {
        promise.set_value(std::move(result));
        return true;
    } catch (...) {
        // Unreachable with valid, uniquely owned and unfulfilled promise and
        // nonthrowing Completion. If a promise implementation nevertheless
        // fails, its destruction abandons the shared state; the client must
        // treat a future exception as unknown, never as proof of rollback.
        return false;
    }
}

Admission denied(domain::Status status) {
    return Admission{status, {}};
}
} // namespace

AdmissionQueue::Lease::Lease(std::shared_ptr<State> state, Job&& job) noexcept
    : state_(std::move(state)), job_(std::move(job)) {}

AdmissionQueue::Lease::Lease(Lease&& other) noexcept
    : state_(std::move(other.state_)), job_(std::move(other.job_)) {
    other.job_.reset();
}

AdmissionQueue::Lease& AdmissionQueue::Lease::operator=(Lease&& other) noexcept {
    if (this != &other) {
        abandon(); // Old ticket may already be executing; do not claim no effects.
        state_ = std::move(other.state_);
        job_ = std::move(other.job_);
        other.job_.reset();
    }
    return *this;
}

AdmissionQueue::Lease::~Lease() {
    abandon();
}

AdmissionQueue::Lease::operator bool() const noexcept {
    return job_.has_value();
}

const domain::Mutation& AdmissionQueue::Lease::mutation() const {
    if (!job_) {
        throw std::logic_error("mutation requested from empty admission lease");
    }
    return job_->mutation;
}

bool AdmissionQueue::Lease::complete(domain::Decision response) noexcept {
    return resolve(Completion{CompletionKind::response, response});
}

bool AdmissionQueue::Lease::abandon() noexcept {
    return resolve(Completion{CompletionKind::abandoned_unknown, std::nullopt});
}

bool AdmissionQueue::Lease::resolve(Completion completion) noexcept {
    if (!job_) {
        return false;
    }
    auto state = std::move(state_);
    bool delivered = false;
    {
        std::lock_guard lock(state->mutex);
        assert(state->in_flight != 0);
        // Keep ownership/capacity until the promise has a result. A woken
        // submitter takes the same mutex, so sees the final counters.
        delivered = resolve_promise(job_->promise, std::move(completion));
        job_.reset();
        --state->in_flight;
    }
    state->changed.notify_all();
    return delivered;
}

AdmissionQueue::AdmissionQueue(QueueLimits limits)
    : state_(std::make_shared<State>(checked_limits(limits))) {}

AdmissionQueue::~AdmissionQueue() {
    (void)close_and_cancel_pending();
}

Admission AdmissionQueue::try_submit(domain::Mutation mutation) {
    if (!domain::valid_mutation(mutation)) {
        return denied(domain::Status::invalid_request);
    }

    auto state = state_;
    std::unique_lock lock(state->mutex);
    if (!state->accepting) {
        return denied(domain::Status::unavailable);
    }
    if (state->queued >= state->limits.max_queued ||
        state->queued + state->in_flight >= state->limits.max_outstanding) {
        return denied(domain::Status::busy);
    }

    // Only admitted jobs allocate a promise. Establish its future before
    // inserting into the already allocated ring; a failed reservation cannot
    // consume a slot. Promise/mutation moves are nonthrowing.
    try {
        Job job(std::move(mutation));
        auto future = job.promise.get_future();
        const auto pos = (state->head + state->queued) % state->ring.size();
        assert(!state->ring[pos]);
        state->ring[pos].emplace(std::move(job));
        ++state->queued;
        lock.unlock();
        state->changed.notify_one();
        return Admission{domain::Status::ok, std::move(future)};
    } catch (const std::bad_alloc&) {
        return denied(domain::Status::unavailable);
    }
}

std::optional<AdmissionQueue::Lease>
AdmissionQueue::pop_locked(const std::shared_ptr<State>& state) noexcept {
    if (!state->may_pop()) {
        return std::nullopt;
    }
    assert(state->ring[state->head]);
    Lease lease(state, std::move(*state->ring[state->head]));
    state->ring[state->head].reset();
    state->head = (state->head + 1U) % state->ring.size();
    --state->queued;
    ++state->in_flight; // Outstanding is unchanged.
    return std::optional<Lease>(std::move(lease));
}

std::optional<AdmissionQueue::Lease> AdmissionQueue::try_pop() {
    auto state = state_;
    std::lock_guard lock(state->mutex);
    return pop_locked(state);
}

std::optional<AdmissionQueue::Lease> AdmissionQueue::wait_pop() {
    auto state = state_;
    std::unique_lock lock(state->mutex);
    state->changed.wait(lock, [&] { return state->pop_ready(); });
    return pop_locked(state);
}

std::optional<AdmissionQueue::Lease>
AdmissionQueue::wait_pop_until(std::chrono::steady_clock::time_point deadline) {
    auto state = state_;
    std::unique_lock lock(state->mutex);
    if (!state->changed.wait_until(lock, deadline, [&] { return state->pop_ready(); })) {
        return std::nullopt;
    }
    return pop_locked(state);
}

void AdmissionQueue::close() noexcept {
    auto state = state_;
    {
        std::lock_guard lock(state->mutex);
        state->accepting = false;
    }
    state->changed.notify_all();
}

std::size_t AdmissionQueue::close_and_cancel_pending() noexcept {
    auto state = state_;
    std::size_t cancelled = 0;
    {
        std::lock_guard lock(state->mutex);
        state->accepting = false;
        while (state->queued != 0) {
            assert(state->ring[state->head]);
            (void)resolve_promise(
                state->ring[state->head]->promise,
                Completion{CompletionKind::cancelled_no_effect, std::nullopt});
            state->ring[state->head].reset();
            state->head = (state->head + 1U) % state->ring.size();
            --state->queued;
            ++cancelled;
        }
    }
    state->changed.notify_all();
    return cancelled;
}

QueueStats AdmissionQueue::stats() const {
    auto state = state_;
    std::lock_guard lock(state->mutex);
    return QueueStats{state->queued, state->in_flight,
                      state->queued + state->in_flight, state->accepting};
}

} // namespace ledgerforge::engine
