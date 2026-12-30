#include <ledgerforge/domain/ledger.hpp>

#include <cstdlib>
#include <iostream>
#include <stdexcept>

using namespace ledgerforge::domain;

#define CHECK(...) do { \
    if (!(__VA_ARGS__)) { \
        std::cerr << __FILE__ << ':' << __LINE__ << ": " #__VA_ARGS__ << '\n'; \
        std::exit(1); \
    } \
} while (false)

namespace {
RequestId id(unsigned value) {
    RequestId out{};
    out.back() = static_cast<std::byte>(value);
    return out;
}

Mutation create(unsigned key, AccountId account) {
    return Mutation{id(key), CreateAccount{account}};
}

Mutation transfer(unsigned key, AccountId from, AccountId to, Amount amount) {
    return Mutation{id(key), Transfer{from, to, amount}};
}

template <typename Exception, typename F>
void must_throw(F&& fn) {
    bool thrown = false;
    try {
        fn();
    } catch (const Exception&) {
        thrown = true;
    }
    CHECK(thrown);
}

void fresh(Ledger& ledger, const Mutation& mutation, Status expected, CommitSeq seq) {
    const auto before = ledger.info();
    const auto prepared = ledger.prepare(mutation);
    CHECK(prepared.decision == Decision{expected, seq, false, true});
    CHECK(ledger.info() == before);
    CHECK(!ledger.outcome(mutation.request_id));
    ledger.apply(prepared);
    CHECK(ledger.info().sequence == seq);
    CHECK(ledger.outcome(mutation.request_id) == Receipt{mutation, expected, seq});
}

void canonical_contracts() {
    constexpr std::string_view golden = "0123456789abcdef0011223344556677";
    const auto parsed = parse_request_id(golden);
    CHECK(parsed);
    CHECK((*parsed)[0] == std::byte{0x01});
    CHECK((*parsed)[7] == std::byte{0xef});
    CHECK((*parsed)[8] == std::byte{0x00});
    CHECK((*parsed)[15] == std::byte{0x77});
    CHECK(format_request_id(*parsed) == golden);
    CHECK(!parse_request_id("00000000000000000000000000000000"));
    CHECK(!parse_request_id("0123456789ABCDEF0011223344556677"));
    CHECK(!parse_request_id("0123456789abcdef001122334455667g"));
    CHECK(!parse_request_id("0123456789abcdef001122334455667"));
    CHECK(!parse_request_id("0123456789abcdef00112233445566770"));
    CHECK(!valid_request_id(RequestId{}));
    CHECK(parse_decimal("0") == 0);
    CHECK(parse_decimal("42") == 42);
    CHECK(parse_decimal("9223372036854775807") == max_value);
    for (const auto invalid : {"", "00", "01", "-1", "+1", " 1", "1 ",
                               "1.0", "1e2", "9223372036854775808", "18446744073709551615",
                               "1111111111111111111111111111111"}) {
        CHECK(!parse_decimal(invalid));
    }
    CHECK(checked_add(max_value - 1, 1) == max_value);
    CHECK(checked_add(max_value, 0) == max_value);
    CHECK(!checked_add(max_value, 1));
    CHECK(!checked_add(max_value + 1, 0));
    CHECK(!checked_add(0, max_value + 1));
    CHECK(is_durable_outcome(Status::applied));
    CHECK(static_cast<std::uint16_t>(Status::balance_overflow) == 4);
    CHECK(!is_durable_outcome(Status::id_conflict));
    CHECK(!is_durable_outcome(static_cast<Status>(333)));
    CHECK(status_name(Status::insufficient_funds) == "INSUFFICIENT_FUNDS");
}

void genesis_and_exact_boundary() {
    must_throw<std::invalid_argument>([] { Ledger invalid(0); });
    must_throw<std::invalid_argument>([] { Ledger invalid(max_value + 1); });
    must_throw<std::invalid_argument>([] { Ledger invalid(1, Limits{0, 100}); });

    Ledger ledger(max_value);
    CHECK(ledger.info() == LedgerInfo{max_value, 0, 1, 0});
    CHECK(ledger.balance(0) == max_value);
    CHECK(!ledger.balance(1));
    fresh(ledger, create(1, max_value), Status::applied, 1);
    CHECK(ledger.balance(max_value) == 0);
    fresh(ledger, transfer(2, 0, max_value, max_value), Status::applied, 2);
    CHECK(ledger.balance(0) == 0);
    CHECK(ledger.balance(max_value) == max_value);
    fresh(ledger, transfer(3, max_value, 0, max_value), Status::applied, 3);
    CHECK(ledger.balance(0) == max_value);
    CHECK(ledger.balance(max_value) == 0);
}

void outcomes_and_idempotency() {
    Ledger ledger(100);
    fresh(ledger, create(1, 7), Status::applied, 1);
    fresh(ledger, create(2, 8), Status::applied, 2);
    fresh(ledger, create(3, 7), Status::account_exists, 3);
    const auto missing = transfer(4, 7, 9, 1);
    const auto unfunded = transfer(5, 7, 8, 30);
    fresh(ledger, missing, Status::account_not_found, 4);
    fresh(ledger, unfunded, Status::insufficient_funds, 5);
    fresh(ledger, create(6, 9), Status::applied, 6);
    fresh(ledger, transfer(7, 0, 7, 70), Status::applied, 7);
    CHECK(ledger.classify(missing) == Decision{Status::account_not_found, 4, true, false});
    CHECK(ledger.classify(unfunded) == Decision{Status::insufficient_funds, 5, true, false});
    const auto retry_create = ledger.classify(create(3, 7));
    CHECK(retry_create == Decision{Status::account_exists, 3, true, false});
    CHECK(ledger.classify(create(1, 7)) == Decision{Status::applied, 1, true, false});
    CHECK(ledger.classify(create(1, 8)) == Decision{Status::id_conflict, 1, false, false});
    CHECK(ledger.classify(transfer(1, 7, 8, 1)) == Decision{Status::id_conflict, 1, false, false});
    CHECK(ledger.classify(transfer(5, 7, 8, 31)) == Decision{Status::id_conflict, 5, false, false});
    const auto before = ledger.info();
    for (const auto& malformed : {create(1, 0), create(1, max_value + 1),
                                  create(0, 77), transfer(7, 0, 7, 0),
                                  transfer(7, 0, 0, 1), transfer(7, 0, max_value + 1, 1),
                                  transfer(7, 0, 7, max_value + 1),
                                  transfer(7, max_value + 1, 7, 1)}) {
        CHECK(ledger.classify(malformed) == Decision{Status::invalid_request, {}, false, false});
        must_throw<std::logic_error>([&] { ledger.apply(ledger.prepare(malformed)); });
    }
    CHECK(ledger.info() == before);
    CHECK(ledger.balance(7) == 70);
    CHECK(ledger.balance(8) == 0);
    CHECK(ledger.balance(9) == 0);
    CHECK(ledger.balance(0) == 30);
    const auto payment = transfer(8, 7, 8, 30);
    fresh(ledger, payment, Status::applied, 8);
    CHECK(ledger.classify(payment) == Decision{Status::applied, 8, true, false});
    must_throw<std::logic_error>([&] { ledger.apply(ledger.prepare(payment)); });
    CHECK(ledger.balance(7) == 40);
    CHECK(ledger.balance(8) == 30);
    CHECK(ledger.info().mutation_count == 8);

    // Reject a transfer exceeding the balance by one.
    const auto overdraw = transfer(9, 7, 8, 41);
    fresh(ledger, overdraw, Status::insufficient_funds, 9);
    CHECK(ledger.balance(7) == 40);
    CHECK(ledger.balance(8) == 30);

    // Correcting the amount requires a new request ID, even after a refusal.
    CHECK(ledger.classify(transfer(9, 7, 8, 40)) == Decision{Status::id_conflict, 9, false, false});
    fresh(ledger, transfer(10, 7, 8, 40), Status::applied, 10);
    CHECK(ledger.classify(overdraw) == Decision{Status::insufficient_funds, 9, true, false});
    CHECK(ledger.balance(7) == 0);
    CHECK(ledger.balance(8) == 70);
}

void capacity_policy() {
    Ledger ledger(10, Limits{2, 4});
    fresh(ledger, create(1, 1), Status::applied, 1);
    const auto before = ledger.info();
    CHECK(ledger.classify(create(2, 2)) == Decision{Status::capacity, {}, false, false});
    CHECK(!ledger.outcome(id(2)));
    CHECK(ledger.info() == before);
    fresh(ledger, create(3, 1), Status::account_exists, 2);
    fresh(ledger, transfer(4, 0, 1, 10), Status::applied, 3);
    fresh(ledger, transfer(5, 0, 1, 1), Status::insufficient_funds, 4);
    CHECK(ledger.classify(transfer(4, 0, 1, 10)) == Decision{Status::applied, 3, true, false});
    CHECK(ledger.classify(transfer(5, 0, 1, 1)) == Decision{Status::insufficient_funds, 4, true, false});
    CHECK(ledger.classify(create(3, 1)) == Decision{Status::account_exists, 2, true, false});
    CHECK(ledger.classify(create(3, 2)) == Decision{Status::id_conflict, 2, false, false});
    CHECK(ledger.classify(create(3, 0)) == Decision{Status::invalid_request, {}, false, false});
    CHECK(ledger.classify(transfer(6, 1, 0, 10)) == Decision{Status::capacity, {}, false, false});
    CHECK(ledger.classify(create(6, 1)) == Decision{Status::capacity, {}, false, false});
    CHECK(ledger.balance(0) == 0);
    CHECK(ledger.balance(1) == 10);
    CHECK(ledger.info() == LedgerInfo{10, 4, 2, 4});
    Ledger exhausted(1, Limits{1, 0});
    CHECK(exhausted.info().mutation_count == 0);
    CHECK(exhausted.classify(create(1, 1)).status == Status::capacity);
}

void apply_and_replay_guards() {
    Ledger ledger(10);
    const auto first = ledger.prepare(create(1, 11));
    const auto stale = ledger.prepare(create(2, 22));
    CHECK(ledger.info().account_count == 1);
    CHECK(!ledger.balance(11));
    ledger.apply(first);
    must_throw<std::logic_error>([&] { ledger.apply(stale); });
    auto forged = ledger.prepare(create(2, 22));
    forged.decision.status = Status::account_exists;
    must_throw<std::logic_error>([&] { ledger.apply(forged); });
    const auto snapshot = ledger.info();
    CHECK(!ledger.replay(create(2, 22), 3, Status::applied));
    CHECK(!ledger.replay(create(2, 22), 2, Status::account_exists));
    CHECK(!ledger.replay(create(2, 0), 2, Status::applied));
    CHECK(!ledger.replay(create(2, 22), 2, Status::unavailable));
    CHECK(!ledger.replay(create(1, 11), 2, Status::applied));
    CHECK(ledger.info() == snapshot);
    CHECK(!ledger.balance(22));
    CHECK(ledger.replay(create(2, 22), 2, Status::applied));
    CHECK(ledger.replay(transfer(3, 11, 22, 1), 3, Status::insufficient_funds));
    CHECK(ledger.replay(transfer(4, 0, 11, 10), 4, Status::applied));
    CHECK(ledger.classify(transfer(3, 11, 22, 1)) ==
          Decision{Status::insufficient_funds, 3, true, false});
    CHECK(ledger.balance(11) == 10);
    CHECK(ledger.balance(22) == 0);
    CHECK(ledger.balance(0) == 0);
}
} // namespace

int main() {
    canonical_contracts();
    genesis_and_exact_boundary();
    outcomes_and_idempotency();
    capacity_policy();
    apply_and_replay_guards();
    std::cout << "domain unit scenarios passed\n";
}
