#include <ledgerforge/engine/admission_queue.hpp>

#include <cstdlib>
#include <iostream>
#include <new>

using namespace ledgerforge;
using namespace ledgerforge::engine;

namespace {
int fail_after = -1;
}

void* operator new(std::size_t size) {
    if (fail_after == 0) {
        throw std::bad_alloc{};
    }
    if (fail_after > 0) {
        --fail_after;
    }
    if (void* allocation = std::malloc(size == 0 ? 1 : size)) {
        return allocation;
    }
    throw std::bad_alloc{};
}

void operator delete(void* pointer) noexcept {
    std::free(pointer);
}

void operator delete(void* pointer, std::size_t) noexcept {
    std::free(pointer);
}

namespace {
#define CHECK(...) do { \
    if (!(__VA_ARGS__)) { \
        std::cerr << __FILE__ << ':' << __LINE__ << ": " #__VA_ARGS__ << '\n'; \
        std::exit(1); \
    } \
} while (false)

domain::Mutation mutation(unsigned key) {
    domain::RequestId id{};
    id.back() = static_cast<std::byte>(key);
    return domain::Mutation{id, domain::CreateAccount{key}};
}

void admission_reservation_failure() {
    int failures = 0;
    bool passed = false;
    for (int position = 0; position < 20; ++position) {
        AdmissionQueue queue({1, 1, 1});
        fail_after = position;
        auto admission = queue.try_submit(mutation(1));
        fail_after = -1;
        if (admission.status == domain::Status::unavailable) {
            ++failures;
            CHECK(!admission.result.valid());
            CHECK(queue.stats() == QueueStats{0, 0, 0, true});
            CHECK(!queue.try_pop());
            admission = queue.try_submit(mutation(1)); // Same capacity remains usable.
        } else {
            passed = true;
        }
        CHECK(admission.status == domain::Status::ok);
        CHECK(admission.result.valid());
        CHECK(queue.stats() == QueueStats{1, 0, 1, true});
        // Saturated or closed admission must not allocate a spare promise.
        fail_after = 0;
        auto denied = queue.try_submit(mutation(2));
        fail_after = -1;
        CHECK(denied.status == domain::Status::busy);
        CHECK(!denied.result.valid());
        CHECK(queue.stats() == QueueStats{1, 0, 1, true});

        auto lease = queue.try_pop();
        CHECK(lease);
        CHECK(queue.stats() == QueueStats{0, 1, 1, true});
        fail_after = 0;
        denied = queue.try_submit(mutation(2));
        fail_after = -1;
        CHECK(denied.status == domain::Status::busy);
        CHECK(!denied.result.valid());
        CHECK(lease->abandon());
        CHECK(admission.result.get() == Completion{CompletionKind::abandoned_unknown, {}});
        CHECK(queue.stats() == QueueStats{0, 0, 0, true});
        queue.close();
        fail_after = 0;
        denied = queue.try_submit(mutation(2));
        fail_after = -1;
        CHECK(denied.status == domain::Status::unavailable);
        CHECK(!denied.result.valid());
        if (passed) {
            break;
        }
    }
    CHECK(passed);
    CHECK(failures > 0);
}
} // namespace

int main() {
    admission_reservation_failure();
    std::cout << "admission queue allocation failure passed\n";
}
