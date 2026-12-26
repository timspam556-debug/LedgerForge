#include <ledgerforge/engine/admission_queue.hpp>

#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <iostream>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <vector>

using namespace ledgerforge;
using namespace ledgerforge::engine;
using namespace std::chrono_literals;

namespace {
#define CHECK(...) do { \
    if (!(__VA_ARGS__)) { \
        std::cerr << __FILE__ << ':' << __LINE__ << ": " #__VA_ARGS__ << '\n'; \
        std::exit(1); \
    } \
} while (false)

domain::Mutation mutation(std::uint64_t number) {
    domain::RequestId rid{};
    const auto account = number;
    for (std::size_t i = 0; i < 8; ++i) {
        rid[i] = static_cast<std::byte>(number % 256U);
        number /= 256U;
    }
    return domain::Mutation{rid, domain::CreateAccount{account}};
}

// A synthetic queue consumer response, deliberately not a committed ledger
// result. Ledger state and durability aren't part of this layer.
const domain::Decision demo_response{domain::Status::ok, std::nullopt, false, false};

template <typename F>
void must_throw(F&& call) {
    bool thrown = false;
    try {
        call();
    } catch (const std::invalid_argument&) {
        thrown = true;
    }
    CHECK(thrown);
}

void check_denied(Admission admission, domain::Status expected) {
    CHECK(admission.status == expected);
    CHECK(!admission.result.valid());
}

void check_accepted(const Admission& admission) {
    CHECK(admission.status == domain::Status::ok);
    CHECK(admission.result.valid());
}

void check_completion(Admission& admission, CompletionKind kind) {
    CHECK(admission.result.wait_for(5s) == std::future_status::ready);
    const auto result = admission.result.get();
    CHECK(result.kind == kind);
    if (kind == CompletionKind::response) {
        CHECK(result.decision == demo_response);
    } else {
        CHECK(!result.decision);
    }
}

void limits_and_shape() {
    must_throw([] { AdmissionQueue invalid({0, 1, 1}); });
    must_throw([] { AdmissionQueue invalid({1, 0, 1}); });
    must_throw([] { AdmissionQueue invalid({1, 1, 0}); });
    must_throw([] { AdmissionQueue invalid({2, 1, 1}); });
    must_throw([] { AdmissionQueue invalid({1, 2, 1}); });
    must_throw([] { AdmissionQueue invalid({1, 1, hard_max_outstanding + 1}); });
    must_throw([] { AdmissionQueue invalid({1, hard_max_in_flight + 1, hard_max_outstanding}); });
    AdmissionQueue queue;
    CHECK(queue.stats() == QueueStats{0, 0, 0, true});
    check_denied(queue.try_submit(mutation(0)), domain::Status::invalid_request);
    CHECK(queue.stats() == QueueStats{0, 0, 0, true});
    CHECK(!queue.try_pop());
    CHECK(!queue.wait_pop_until(std::chrono::steady_clock::now() + 1ms));
    queue.close();
    check_denied(queue.try_submit(mutation(1)), domain::Status::unavailable);
    CHECK(!queue.wait_pop());
    CHECK(queue.stats() == QueueStats{0, 0, 0, false});
}

void queued_inflight_and_combined_cap() {
    AdmissionQueue queue({2, 2, 3});
    auto a = queue.try_submit(mutation(1));
    auto b = queue.try_submit(mutation(2));
    check_accepted(a);
    check_accepted(b);
    check_denied(queue.try_submit(mutation(3)), domain::Status::busy);
    auto first = queue.try_pop();
    CHECK(first && first->mutation() == mutation(1));
    auto c = queue.try_submit(mutation(3));
    check_accepted(c);
    CHECK(queue.stats() == QueueStats{2, 1, 3, true});
    auto second = queue.try_pop();
    CHECK(second && second->mutation() == mutation(2));
    CHECK(queue.stats() == QueueStats{1, 2, 3, true});
    CHECK(!queue.try_pop());
    check_denied(queue.try_submit(mutation(4)), domain::Status::busy);
    CHECK(!queue.wait_pop_until(std::chrono::steady_clock::now() + 1ms));

    CHECK(first->complete(demo_response));
    CHECK(!first->complete(demo_response));
    CHECK(!first->abandon());
    check_completion(a, CompletionKind::response);
    auto third = queue.try_pop();
    CHECK(third && third->mutation() == mutation(3));
    CHECK(queue.stats() == QueueStats{0, 2, 2, true});
    auto d = queue.try_submit(mutation(4));
    check_accepted(d);
    CHECK(queue.stats() == QueueStats{1, 2, 3, true});
    CHECK(!queue.try_pop());
    CHECK(second->complete(demo_response));
    check_completion(b, CompletionKind::response);
    CHECK(third->complete(demo_response));
    check_completion(c, CompletionKind::response);
    auto fourth = queue.try_pop();
    CHECK(fourth && fourth->mutation() == mutation(4));
    CHECK(fourth->complete(demo_response));
    check_completion(d, CompletionKind::response);
    CHECK(queue.stats() == QueueStats{0, 0, 0, true});
}

void duplicate_jobs_and_dropped_future() {
    AdmissionQueue queue({3, 2, 3});
    auto dropped = queue.try_submit(mutation(1));
    check_accepted(dropped);
    dropped.result = {}; // Client drops its future, not the queue reservation.
    auto b = queue.try_submit(mutation(1));
    check_accepted(b);
    auto first = queue.try_pop();
    auto second = queue.try_pop();
    CHECK(first && second);
    CHECK(first->mutation() == second->mutation());
    auto c = queue.try_submit(mutation(1));
    check_accepted(c);
    for (int attempt = 0; attempt < 100; ++attempt) {
        check_denied(queue.try_submit(mutation(1)), domain::Status::busy);
        CHECK(!queue.try_pop());
        CHECK(queue.stats() == QueueStats{1, 2, 3, true});
    }
    CHECK(first->complete(demo_response)); // Completion still works without a future.
    auto third = queue.try_pop();
    CHECK(third);
    CHECK(second->abandon());
    check_completion(b, CompletionKind::abandoned_unknown);
    CHECK(third->complete(demo_response));
    check_completion(c, CompletionKind::response);
    CHECK(queue.stats() == QueueStats{0, 0, 0, true});
}

void close_drain_and_cancel() {
    AdmissionQueue queue({3, 1, 3});
    auto a = queue.try_submit(mutation(1));
    auto b = queue.try_submit(mutation(2));
    auto c = queue.try_submit(mutation(3));
    auto first = queue.try_pop();
    CHECK(first);
    queue.close();
    queue.close();
    CHECK(queue.stats() == QueueStats{2, 1, 3, false});
    check_denied(queue.try_submit(mutation(4)), domain::Status::unavailable);
    CHECK(!queue.wait_pop_until(std::chrono::steady_clock::now() + 1ms));
    CHECK(first->complete(demo_response));
    auto second = queue.wait_pop();
    CHECK(second && second->mutation() == mutation(2));
    CHECK(queue.close_and_cancel_pending() == 1);
    CHECK(queue.close_and_cancel_pending() == 0);
    CHECK(queue.stats() == QueueStats{0, 1, 1, false});
    CHECK(b.result.wait_for(0ms) != std::future_status::ready);
    check_completion(c, CompletionKind::cancelled_no_effect);
    CHECK(!queue.wait_pop()); // No queued work remains, although one lease exists.
    CHECK(second->complete(demo_response));
    check_completion(a, CompletionKind::response);
    check_completion(b, CompletionKind::response);
    CHECK(queue.stats() == QueueStats{0, 0, 0, false});
}

void ownership_and_lifetime() {
    Admission a{domain::Status::unavailable, {}};
    Admission b{domain::Status::unavailable, {}};
    Admission queued{domain::Status::unavailable, {}};
    std::optional<AdmissionQueue::Lease> survivor;
    {
        AdmissionQueue queue({3, 2, 3});
        a = queue.try_submit(mutation(1));
        b = queue.try_submit(mutation(2));
        queued = queue.try_submit(mutation(3));
        auto first = queue.try_pop();
        auto second = queue.try_pop();
        CHECK(first && second);
        // Move assignment must finish old lease as unknown and preserve new one.
        *first = std::move(*second);
        CHECK(!static_cast<bool>(*second));
        CHECK(!second->complete(demo_response));
        CHECK(!second->abandon());
        CHECK(first->mutation() == mutation(2));
        check_completion(a, CompletionKind::abandoned_unknown);
        CHECK(queue.stats() == QueueStats{1, 1, 2, true});
        survivor = std::move(first);
        CHECK(survivor && static_cast<bool>(*survivor));
        CHECK(!static_cast<bool>(*first));
        CHECK(!first->complete(demo_response));
        CHECK(queue.stats() == QueueStats{1, 1, 2, true});
        // Queue object dies, queued job cancelled; handed-out lease remains.
    }
    check_completion(queued, CompletionKind::cancelled_no_effect);
    CHECK(b.result.wait_for(0ms) != std::future_status::ready);
    CHECK(survivor->complete(demo_response));
    CHECK(!survivor->complete(demo_response));
    check_completion(b, CompletionKind::response);

    // Implicit lease destruction never silently strands the submitter.
    AdmissionQueue queue;
    auto d = queue.try_submit(mutation(4));
    {
        auto lease = queue.try_pop();
        CHECK(lease);
    }
    check_completion(d, CompletionKind::abandoned_unknown);
    CHECK(queue.stats().outstanding == 0);

    // Drop future while lease in-flight; closing must not erase reservation.
    auto dropped = queue.try_submit(mutation(5));
    auto lease = queue.try_pop();
    CHECK(lease);
    dropped.result = {};
    queue.close();
    CHECK(queue.close_and_cancel_pending() == 0);
    CHECK(queue.stats() == QueueStats{0, 1, 1, false});
    CHECK(lease->abandon());
    CHECK(queue.stats() == QueueStats{0, 0, 0, false});
}

void waiter_notifications() {
    AdmissionQueue queue({2, 1, 2});
    std::promise<void> entered;
    auto ready = entered.get_future();
    std::promise<bool> consumer_result;
    auto done = consumer_result.get_future();
    std::jthread consumer([&] {
        entered.set_value();
        auto lease = queue.wait_pop();
        CHECK(lease && lease->mutation() == mutation(1));
        CHECK(lease->complete(demo_response));
        consumer_result.set_value(true);
    });
    CHECK(ready.wait_for(5s) == std::future_status::ready);
    auto a = queue.try_submit(mutation(1));
    CHECK(done.wait_for(5s) == std::future_status::ready && done.get());
    check_completion(a, CompletionKind::response);
    consumer.join();

    // A queued job cannot dequeue until the last in-flight reservation frees.
    auto b = queue.try_submit(mutation(2));
    auto held = queue.try_pop();
    auto c = queue.try_submit(mutation(3));
    CHECK(held);
    std::promise<void> waiting;
    auto waiting_future = waiting.get_future();
    std::promise<bool> follower_result;
    auto follower_done = follower_result.get_future();
    std::jthread follower([&] {
        waiting.set_value();
        auto lease = queue.wait_pop_until(std::chrono::steady_clock::now() + 5s);
        CHECK(lease && lease->mutation() == mutation(3));
        CHECK(lease->complete(demo_response));
        follower_result.set_value(true);
    });
    CHECK(waiting_future.wait_for(5s) == std::future_status::ready);
    CHECK(queue.stats() == QueueStats{1, 1, 2, true});
    CHECK(held->complete(demo_response));
    CHECK(follower_done.wait_for(5s) == std::future_status::ready && follower_done.get());
    follower.join();
    check_completion(b, CompletionKind::response);
    check_completion(c, CompletionKind::response);

    std::promise<void> close_waiting;
    auto close_ready = close_waiting.get_future();
    std::promise<bool> close_result;
    auto close_done = close_result.get_future();
    std::jthread closer_waiter([&] {
        close_waiting.set_value();
        close_result.set_value(!queue.wait_pop());
    });
    CHECK(close_ready.wait_for(5s) == std::future_status::ready);
    queue.close();
    CHECK(close_done.wait_for(5s) == std::future_status::ready && close_done.get());
    closer_waiter.join();
}

void ordered_multi_producer() {
    constexpr std::size_t producers = 3;
    constexpr std::size_t rounds = 20;
    constexpr std::size_t total = producers * rounds;
    AdmissionQueue queue({total, 1, total});
    std::array<std::vector<Admission>, producers> receipts;
    std::mutex gate;
    std::condition_variable turn_changed;
    std::size_t turn = 0;
    {
        std::vector<std::jthread> threads;
        for (std::size_t producer = 0; producer < producers; ++producer) {
            threads.emplace_back([&, producer] {
                for (std::size_t round = 0; round < rounds; ++round) {
                    const auto ticket = round * producers + producer;
                    std::unique_lock lock(gate);
                    turn_changed.wait(lock, [&] { return turn == ticket; });
                    auto a = queue.try_submit(mutation(ticket + 1));
                    check_accepted(a);
                    receipts[producer].push_back(std::move(a));
                    ++turn;
                    lock.unlock();
                    turn_changed.notify_all();
                }
            });
        }
    }
    queue.close();
    for (std::size_t ticket = 0; ticket < total; ++ticket) {
        auto lease = queue.wait_pop();
        CHECK(lease && lease->mutation() == mutation(ticket + 1));
        CHECK(lease->complete(demo_response));
    }
    CHECK(!queue.wait_pop());
    for (auto& producer : receipts) {
        for (auto& receipt : producer) {
            check_completion(receipt, CompletionKind::response);
        }
    }
    CHECK(queue.stats() == QueueStats{0, 0, 0, false});
}

void concurrent_multi_producer_and_consumer() {
    constexpr std::size_t producers = 4;
    constexpr std::size_t rounds = 180;
    constexpr std::size_t total = producers * rounds;
    AdmissionQueue queue({total, 4, total});
    std::array<std::vector<Admission>, producers> receipts;
    std::vector<std::uint64_t> seen;

    std::jthread writer([&] {
        while (auto lease = queue.wait_pop()) {
            seen.push_back(std::get<domain::CreateAccount>(lease->mutation().payload).account_id);
            CHECK(lease->complete(demo_response));
        }
    });
    {
        std::vector<std::jthread> threads;
        for (std::size_t producer = 0; producer < producers; ++producer) {
            threads.emplace_back([&, producer] {
                for (std::size_t round = 0; round < rounds; ++round) {
                    auto a = queue.try_submit(mutation(producer * rounds + round + 1));
                    check_accepted(a);
                    receipts[producer].push_back(std::move(a));
                }
            });
        }
    }
    queue.close();
    writer.join();
    CHECK(seen.size() == total);
    // Overlapping producer calls have no externally meaningful total order.
    // Every producer's nonoverlapping calls retain their order, and no loss or
    // duplication is permitted. The ordered test above fixes a global order.
    std::array<std::size_t, producers> next{};
    for (auto account : seen) {
        CHECK(account >= 1 && account <= total);
        const auto producer = (account - 1) / rounds;
        const auto sequence = (account - 1) % rounds;
        CHECK(sequence == next[producer]++);
    }
    for (auto count : next) {
        CHECK(count == rounds);
    }
    for (auto& producer : receipts) {
        for (auto& receipt : producer) {
            check_completion(receipt, CompletionKind::response);
        }
    }
    CHECK(queue.stats() == QueueStats{0, 0, 0, false});
}

void close_while_submitting() {
    for (int iteration = 0; iteration < 40; ++iteration) {
        AdmissionQueue queue({1, 1, 1});
        std::promise<void> ready;
        auto ready_future = ready.get_future();
        Admission result{domain::Status::unavailable, {}};
        std::jthread producer([&] {
            ready.set_value();
            result = queue.try_submit(mutation(1));
        });
        CHECK(ready_future.wait_for(5s) == std::future_status::ready);
        const auto cancelled = queue.close_and_cancel_pending();
        producer.join();
        if (result.status == domain::Status::ok) {
            CHECK(cancelled == 1);
            check_completion(result, CompletionKind::cancelled_no_effect);
        } else {
            CHECK(cancelled == 0);
            check_denied(std::move(result), domain::Status::unavailable);
        }
        CHECK(queue.stats() == QueueStats{0, 0, 0, false});
    }
}
} // namespace

int main() {
    limits_and_shape();
    queued_inflight_and_combined_cap();
    duplicate_jobs_and_dropped_future();
    close_drain_and_cancel();
    ownership_and_lifetime();
    waiter_notifications();
    ordered_multi_producer();
    concurrent_multi_producer_and_consumer();
    close_while_submitting();
    std::cout << "admission queue unit scenarios passed\n";
}
