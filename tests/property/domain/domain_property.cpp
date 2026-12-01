#include <ledgerforge/domain/ledger.hpp>

#include <array>
#include <cstdlib>
#include <iostream>
#include <map>
#include <random>
#include <vector>

using namespace ledgerforge::domain;

namespace {
std::uint64_t current_seed = 0;
std::size_t step = 0;

#define CHECK(...) do { \
    if (!(__VA_ARGS__)) { \
        std::cerr << "seed=" << current_seed << " step=" << step << " line=" \
                  << __LINE__ << ": " #__VA_ARGS__ << '\n'; \
        std::exit(1); \
    } \
} while (false)

RequestId id(std::uint64_t number) {
    RequestId bytes{};
    for (std::size_t i = 0; i < 8; ++i) {
        bytes[i] = static_cast<std::byte>(number % 256U);
        number /= 256U;
    }
    return bytes;
}

// Independent reference: ordered maps, direct predicate/transition, no calls
// to production validation, arithmetic, classification or transition helpers.
constexpr std::uint64_t bound = 9223372036854775807ULL;

struct Reference {
    std::map<AccountId, Amount> accounts;
    std::map<RequestId, Receipt> receipts;
    std::size_t account_limit;
    std::size_t record_limit;

    Reference(Amount supply, Limits limits)
        : accounts{{0, supply}}, account_limit(limits.max_accounts),
          record_limit(limits.max_mutations) {}

    Decision execute(const Mutation& mutation) {
        const auto* create = std::get_if<CreateAccount>(&mutation.payload);
        const auto* transfer = std::get_if<Transfer>(&mutation.payload);
        const auto no_record = [](Status status) {
            return Decision{status, std::nullopt, false, false};
        };
        bool nonzero = false;
        for (auto byte : mutation.request_id) {
            nonzero |= byte != std::byte{};
        }
        if (!nonzero ||
            (create != nullptr && (create->account_id == 0 || create->account_id > bound)) ||
            (transfer != nullptr &&
             (transfer->from > bound || transfer->to > bound || transfer->from == transfer->to ||
              transfer->amount == 0 || transfer->amount > bound))) {
            return no_record(Status::invalid_request);
        }
        if (const auto it = receipts.find(mutation.request_id); it != receipts.end()) {
            const auto& prior = it->second;
            if (prior.mutation.payload == mutation.payload) {
                return {prior.status, prior.sequence, true, false};
            }
            return {Status::id_conflict, prior.sequence, false, false};
        }
        if (receipts.size() == record_limit) {
            return no_record(Status::capacity);
        }
        Status status = Status::applied;
        if (create != nullptr) {
            if (accounts.count(create->account_id) == 1U) {
                status = Status::account_exists;
            } else if (accounts.size() == account_limit) {
                return no_record(Status::capacity);
            } else {
                accounts.insert({create->account_id, 0});
            }
        } else {
            CHECK(transfer != nullptr);
            if (accounts.count(transfer->from) == 0 || accounts.count(transfer->to) == 0) {
                status = Status::account_not_found;
            } else if (accounts.at(transfer->from) < transfer->amount) {
                status = Status::insufficient_funds;
            } else if (accounts.at(transfer->to) > bound - transfer->amount) {
                status = Status::balance_overflow;
            } else {
                accounts.at(transfer->to) += transfer->amount;
                accounts.at(transfer->from) -= transfer->amount;
            }
        }
        const auto seq = static_cast<CommitSeq>(receipts.size()) + 1U;
        receipts.insert({mutation.request_id, Receipt{mutation, status, seq}});
        return {status, seq, false, true};
    }
};

void compare(const Ledger& actual, const Reference& model, Amount supply) {
    const auto state = actual.info();
    CHECK(state.supply == supply);
    CHECK(state.sequence == model.receipts.size());
    CHECK(state.mutation_count == model.receipts.size());
    CHECK(state.account_count == model.accounts.size());
    Amount sum = 0;
    for (const auto& [account, balance] : model.accounts) {
        CHECK(actual.balance(account) == balance);
        CHECK(balance <= supply - sum);
        sum += balance;
    }
    CHECK(sum == supply);
    for (AccountId account = 0; account <= 17; ++account) {
        const auto pos = model.accounts.find(account);
        if (pos == model.accounts.end()) {
            CHECK(!actual.balance(account));
        }
    }
    CHECK(!actual.balance(bound + 1));
}

void trial(std::uint64_t seed) {
    current_seed = seed;
    step = 0;
    std::mt19937_64 rng(seed);
    const Amount supply = seed % 2 == 0 ? bound : 100;
    const Limits limits{seed % 3 == 0 ? std::size_t{8} : std::size_t{32},
                        seed % 4 == 0 ? std::size_t{95} : std::size_t{1500}};
    Ledger actual(supply, limits);
    Reference expected(supply, limits);
    std::vector<Mutation> requests;
    std::vector<Receipt> log;
    std::array<unsigned, 13> outcomes{};
    const auto account = [&]() -> AccountId {
        const auto choice = rng() % 30;
        if (choice == 0) return bound + 1;
        if (choice == 1) return bound;
        return rng() % 18;
    };
    for (; step < 1000; ++step) {
        Mutation mutation{};
        const auto mode = rng() % 8;
        if (!requests.empty() && mode == 0) {
            mutation = requests[rng() % requests.size()];
        } else {
            mutation.request_id = id(rng() % 1200);
            if (mode < 3) {
                mutation.payload = CreateAccount{account()};
            } else {
                const auto amount_case = rng() % 5;
                const Amount amount = amount_case == 0 ? Amount{0} :
                                      amount_case == 1 ? supply :
                                      amount_case == 2 ? bound + 1 :
                                      rng() % 26;
                mutation.payload = Transfer{account(), account(), amount};
            }
        }
        requests.push_back(mutation);
        const auto before = actual.info();
        const auto prepared = actual.prepare(mutation);
        CHECK(actual.info() == before);
        CHECK(prepared.decision == actual.classify(mutation));
        const auto want = expected.execute(mutation);
        CHECK(want == prepared.decision);
        ++outcomes[static_cast<std::size_t>(want.status)];
        if (want.needs_record) {
            actual.apply(prepared);
            log.push_back({mutation, want.status, *want.sequence});
            CHECK(actual.outcome(mutation.request_id) == log.back());
        } else {
            CHECK(actual.info() == before);
        }
        if (const auto it = expected.receipts.find(mutation.request_id);
            it != expected.receipts.end()) {
            CHECK(actual.outcome(mutation.request_id) == it->second);
        } else {
            CHECK(!actual.outcome(mutation.request_id));
        }
        compare(actual, expected, supply);
    }
    CHECK(outcomes[static_cast<std::size_t>(Status::applied)] > 0);
    CHECK(outcomes[static_cast<std::size_t>(Status::invalid_request)] > 0);
    CHECK(outcomes[static_cast<std::size_t>(Status::id_conflict)] > 0);
    CHECK(outcomes[static_cast<std::size_t>(Status::account_not_found)] > 0);

    // Independent restart input, and exact sequence/outcome/identity matching.
    Ledger rebuilt(supply, limits);
    for (const auto& entry : log) {
        CHECK(rebuilt.replay(entry.mutation, entry.sequence, entry.status));
        CHECK(!rebuilt.replay(entry.mutation, entry.sequence, entry.status));
        CHECK(rebuilt.outcome(entry.mutation.request_id) == entry);
    }
    compare(rebuilt, expected, supply);
    for (const auto& [rid, receipt] : expected.receipts) {
        CHECK(rebuilt.outcome(rid) == receipt);
        CHECK(rebuilt.classify(receipt.mutation) ==
              Decision{receipt.status, receipt.sequence, true, false});
    }
}
} // namespace

int main() {
    for (std::uint64_t seed = 1; seed <= 24; ++seed) {
        trial(seed);
    }
    std::cout << "domain property: 24 seeds x 1000 operations, replay compared\n";
}
