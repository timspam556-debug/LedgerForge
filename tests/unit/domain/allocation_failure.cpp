#include <ledgerforge/domain/ledger.hpp>

#include <cstdlib>
#include <iostream>
#include <new>

using namespace ledgerforge::domain;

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

void operator delete(void* ptr) noexcept {
    std::free(ptr);
}

void operator delete(void* ptr, std::size_t) noexcept {
    std::free(ptr);
}

namespace {

#define CHECK(...) do { \
    if (!(__VA_ARGS__)) { \
        std::cerr << __FILE__ << ':' << __LINE__ << ": " #__VA_ARGS__ << '\n'; \
        std::exit(1); \
    } \
} while (false)

RequestId id(unsigned value) {
    RequestId result{};
    result.back() = static_cast<std::byte>(value);
    return result;
}

void test_create() {
    unsigned failures = 0;
    bool passed = false;
    for (int position = 0; position < 20; ++position) {
        Ledger ledger(100);
        const Mutation mutation{id(1), CreateAccount{42}};
        const auto before = ledger.info();
        const auto prepared = ledger.prepare(mutation);
        fail_after = position;
        try {
            ledger.apply(prepared);
        } catch (const std::bad_alloc&) {
            fail_after = -1;
            ++failures;
            CHECK(ledger.info() == before);
            CHECK(!ledger.balance(42));
            CHECK(!ledger.outcome(mutation.request_id));
            CHECK(ledger.balance(0) == 100);
            CHECK(ledger.classify(mutation) == prepared.decision);
            ledger.apply(prepared); // State remains usable after failed allocation.
            CHECK(ledger.balance(42) == 0);
            CHECK(ledger.outcome(mutation.request_id) ==
                  Receipt{mutation, Status::applied, 1});
            continue;
        }
        fail_after = -1;
        passed = true;
        CHECK(ledger.balance(42) == 0);
        CHECK(ledger.outcome(mutation.request_id) ==
              Receipt{mutation, Status::applied, 1});
        break;
    }
    // Both maps allocate nodes; exercise at least one failure in each insertion.
    CHECK(passed);
    CHECK(failures >= 2);
}

void test_transfer_or_rejection(bool should_apply) {
    unsigned failures = 0;
    bool passed = false;
    for (int position = 0; position < 20; ++position) {
        Ledger ledger(100);
        ledger.apply(ledger.prepare(Mutation{id(1), CreateAccount{42}}));
        const Mutation mutation{id(2), Transfer{0, 42, should_apply ? Amount{50} : Amount{101}}};
        const auto before = ledger.info();
        const auto prepared = ledger.prepare(mutation);
        const Status expected = should_apply ? Status::applied : Status::insufficient_funds;
        CHECK(prepared.decision.status == expected);
        fail_after = position;
        try {
            ledger.apply(prepared);
        } catch (const std::bad_alloc&) {
            fail_after = -1;
            ++failures;
            CHECK(ledger.info() == before);
            CHECK(!ledger.outcome(mutation.request_id));
            CHECK(ledger.balance(0) == 100);
            CHECK(ledger.balance(42) == 0);
            ledger.apply(prepared);
            CHECK(ledger.outcome(mutation.request_id) == Receipt{mutation, expected, 2});
            CHECK(ledger.balance(0) == (should_apply ? 50 : 100));
            CHECK(ledger.balance(42) == (should_apply ? 50 : 0));
            continue;
        }
        fail_after = -1;
        passed = true;
        CHECK(ledger.outcome(mutation.request_id) == Receipt{mutation, expected, 2});
        CHECK(ledger.balance(0) == (should_apply ? 50 : 100));
        CHECK(ledger.balance(42) == (should_apply ? 50 : 0));
        break;
    }
    CHECK(passed);
    CHECK(failures >= 1);
}
} // namespace

int main() {
    test_create();
    test_transfer_or_rejection(true);
    test_transfer_or_rejection(false);
    std::cout << "allocation failure strong exception guarantee passed\n";
}
