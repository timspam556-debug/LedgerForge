#include <ledgerforge/engine/concurrent_ledger.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <barrier>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <future>
#include <iostream>
#include <latch>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace ledgerforge::engine;
using namespace std::chrono_literals;
namespace d = ledgerforge::domain;
namespace fs = std::filesystem;
namespace {
constexpr std::size_t producers = 4;
constexpr std::size_t readers = 2;
constexpr std::size_t phases = 8;
constexpr std::size_t batch = 16;
constexpr std::size_t attempts_per_producer = phases * batch;
constexpr std::size_t samples_per_phase = 24;
constexpr std::size_t samples_per_reader = phases * samples_per_phase;
constexpr d::Amount supply = 10000;
constexpr d::AccountId missing_account = 9999;
constexpr std::uint64_t missing_id = 900000;
constexpr std::array<std::uint64_t, 2> seeds{0x4c4633303442ULL, 0x9e3779b97f4a7c15ULL};

void check(bool value, const char* text, int line) {
    if (!value) throw std::runtime_error(std::string("line ") + std::to_string(line) + ": " + text);
}
#define REQUIRE(expr) check(static_cast<bool>(expr), #expr, __LINE__)

class TestRoot {
public:
    TestRoot() {
        const auto token = std::chrono::steady_clock::now().time_since_epoch().count();
        for (int i = 0; i < 100; ++i) {
            auto dir = fs::temp_directory_path() /
                ("ledgerforge-concurrent-property-" + std::to_string(token) + "-" + std::to_string(i));
            if (fs::create_directory(dir)) { root_ = std::move(dir); return; }
        }
        throw std::runtime_error("cannot create isolated property root");
    }
    ~TestRoot() noexcept { std::error_code ec; fs::remove_all(root_, ec); }
    TestRoot(const TestRoot&) = delete;
    TestRoot& operator=(const TestRoot&) = delete;
    fs::path next() { return root_ / std::to_string(next_++); }
private:
    fs::path root_;
    unsigned next_ = 0;
};

// Explicit, reproducible unsigned arithmetic; no std::uniform_int_distribution
// implementation differences or random shared state between producer threads.
class SplitMix64 {
public:
    explicit SplitMix64(std::uint64_t seed) : state_(seed) {}
    std::uint64_t next() noexcept {
        auto z = (state_ += 0x9e3779b97f4a7c15ULL);
        z = (z ^ (z >> 30U)) * 0xbf58476d1ce4e5b9ULL;
        z = (z ^ (z >> 27U)) * 0x94d049bb133111ebULL;
        return z ^ (z >> 31U);
    }
    std::uint64_t pick(std::uint64_t bound) noexcept { return next() % bound; }
private:
    std::uint64_t state_;
};

d::RequestId rid(std::uint64_t n) {
    d::RequestId value{};
    for (std::size_t i = 0; i < 8; ++i) {
        value[value.size() - 1 - i] = static_cast<std::byte>(n & 0xffU);
        n >>= 8U;
    }
    return value;
}
d::Mutation create(std::uint64_t n, d::AccountId a) { return {rid(n), d::CreateAccount{a}}; }
d::Mutation transfer(std::uint64_t n, d::AccountId a, d::AccountId b, d::Amount amount) {
    return {rid(n), d::Transfer{a, b, amount}};
}
std::string describe(const d::Mutation& m) {
    auto result = d::format_request_id(m.request_id);
    if (const auto* c = std::get_if<d::CreateAccount>(&m.payload))
        return result + " create " + std::to_string(c->account_id);
    const auto& t = std::get<d::Transfer>(m.payload);
    return result + " transfer " + std::to_string(t.from) + "->" + std::to_string(t.to) +
           " amount=" + std::to_string(t.amount);
}

using Plan = std::array<std::array<d::Mutation, attempts_per_producer>, producers>;
Plan make_plan(std::uint64_t seed) {
    Plan plan{};
    for (std::size_t p = 0; p < producers; ++p) {
        SplitMix64 rng(seed ^ (0xd1b54a32d192ed03ULL * (p + 1)));
        for (std::size_t phase = 0; phase < phases; ++phase) {
            auto& row = plan[p];
            const auto start = phase * batch;
            const auto unique = [p, start](std::size_t i) { return 1000 + p * attempts_per_producer + start + i; };
            const auto shared = 500 + phase * 2;
            row[start] = transfer(shared, 0, 1, 1); // exact concurrent duplicates
            // Same ID but differing payload and operation across producers;
            // which producer wins is intentionally unspecified.
            row[start + 1] = p % 2 == 0 ? create(shared + 1, 200 + phase * 4 + p)
                                        : transfer(shared + 1, 0, 2, p + 1);
            row[start + 2] = row[start + 1]; // own payload retry of racing ID
            row[start + 3] = transfer(unique(3), 1, 0, supply + 1); // guaranteed rejection
            row[start + 4] = transfer(unique(4), missing_account, 0, 1); // missing
            row[start + 5] = create(unique(5), 100 + phase); // racing account creation
            for (std::size_t i = 6; i < batch; ++i) {
                if (rng.pick(5) == 0) {
                    row[start + i] = create(unique(i), 300 + rng.pick(16));
                } else {
                    const d::AccountId source = rng.pick(5);
                    const d::AccountId destination = (source + 1 + rng.pick(4)) % 5;
                    row[start + i] = transfer(unique(i), source, destination, 1 + rng.pick(2000));
                }
            }
        }
    }
    return plan;
}

// Independent reference: map of integer balances and immutable receipts.
// It does not call Ledger::prepare/classify/replay, SerialLedger, WAL codec,
// or product funds arithmetic. The only reused types are value DTOs.
struct Snapshot {
    std::map<d::AccountId, d::Amount> accounts;
    d::LedgerInfo info;
};
class Oracle {
public:
    Oracle() {
        accounts.emplace(0, supply);
        remember();
    }
    d::Decision fresh(const d::Mutation& m) {
        REQUIRE(!receipts.contains(m.request_id));
        auto status = d::Status::applied;
        if (const auto* c = std::get_if<d::CreateAccount>(&m.payload)) {
            if (accounts.contains(c->account_id)) status = d::Status::account_exists;
            else accounts.emplace(c->account_id, 0);
            offset += 60;
        } else {
            const auto& t = std::get<d::Transfer>(m.payload);
            const auto a = accounts.find(t.from);
            const auto b = accounts.find(t.to);
            if (a == accounts.end() || b == accounts.end()) {
                status = d::Status::account_not_found;
            } else if (a->second < t.amount) {
                status = d::Status::insufficient_funds;
            } else {
                a->second -= t.amount;
                b->second += t.amount;
                // All values are independently bounded by fixed supply.
            }
            offset += 76;
        }
        ++sequence;
        REQUIRE(receipts.emplace(m.request_id, d::Receipt{m, status, sequence}).second);
        remember();
        return {status, sequence, false, false};
    }
    d::Decision known(const d::Mutation& m) const {
        const auto& r = receipts.at(m.request_id);
        if (r.mutation == m) return {r.status, r.sequence, true, false};
        return {d::Status::id_conflict, r.sequence, false, false};
    }
    std::optional<d::Receipt> outcome(const d::RequestId& id, d::CommitSeq observed) const {
        const auto found = receipts.find(id);
        if (found == receipts.end() || found->second.sequence > observed) return {};
        return found->second;
    }
    std::optional<d::Amount> balance(d::AccountId id, d::CommitSeq observed) const {
        const auto& historical = history.at(static_cast<std::size_t>(observed)).accounts;
        auto found = historical.find(id);
        if (found == historical.end()) return {};
        return found->second;
    }
    const Snapshot& snapshot(d::CommitSeq seq) const {
        return history.at(static_cast<std::size_t>(seq));
    }
    d::LedgerInfo info() const {
        return {supply, sequence, accounts.size(), receipts.size()};
    }
    std::map<d::AccountId, d::Amount> accounts;
    std::map<d::RequestId, d::Receipt> receipts;
    std::vector<Snapshot> history;
    d::CommitSeq sequence = 0;
    std::uint64_t offset = 40;
private:
    void remember() {
        d::Amount sum = 0;
        for (const auto& pair : accounts) {
            REQUIRE(pair.second <= supply && sum <= supply - pair.second);
            sum += pair.second;
        }
        REQUIRE(sum == supply && receipts.size() == sequence);
        history.push_back({accounts, info()});
    }
};

struct Attempt {
    std::optional<Completion> completion;
};
using Attempts = std::array<std::array<Attempt, attempts_per_producer>, producers>;
struct Sample {
    d::AccountId requested_account{};
    d::RequestId requested_id{};
    AccountRead account{};
    OutcomeRead outcome{};
    d::LedgerInfo status{};
};
using Samples = std::array<std::array<Sample, samples_per_reader>, readers>;

bool fresh_terminal(const d::Decision& decision) noexcept {
    // Intentionally explicit terminal enum list, not domain classification.
    const auto status = decision.status;
    return !decision.replayed &&
           (status == d::Status::applied || status == d::Status::account_exists ||
            status == d::Status::account_not_found || status == d::Status::insufficient_funds ||
            status == d::Status::balance_overflow);
}
void explain(std::uint64_t seed, std::size_t p, std::size_t i, const d::Mutation& m,
             const std::optional<Completion>& completion) {
    std::cerr << "seed=" << seed << " producer=" << p << " index=" << i
              << " " << describe(m);
    if (completion && completion->decision) {
        const auto& r = *completion->decision;
        std::cerr << " actual=" << d::status_name(r.status) << " seq=";
        if (r.sequence) std::cerr << *r.sequence;
        else std::cerr << "none";
        std::cerr << " replay=" << r.replayed;
    }
    std::cerr << '\n';
}

struct Indexed {
    std::size_t producer, index;
    d::CommitSeq sequence;
};
void verify_mutations(std::uint64_t seed, const Plan& plan, const Attempts& attempts, Oracle& oracle) {
    std::vector<Indexed> fresh;
    fresh.reserve(producers * attempts_per_producer);
    for (std::size_t p = 0; p < producers; ++p) {
        for (std::size_t i = 0; i < attempts_per_producer; ++i) {
            const auto& a = attempts[p][i].completion;
            try {
                REQUIRE(a && a->kind == CompletionKind::response && a->decision);
                const auto& v = *a->decision;
                REQUIRE(v.sequence && !v.needs_record);
                if (fresh_terminal(v)) fresh.push_back({p, i, *v.sequence});
                else REQUIRE(v.replayed || v.status == d::Status::id_conflict);
            } catch (...) { explain(seed, p, i, plan[p][i], a); throw; }
        }
    }
    std::sort(fresh.begin(), fresh.end(), [](const Indexed& a, const Indexed& b) {
        return a.sequence < b.sequence;
    });
    for (const auto& entry : fresh) {
        const auto& m = plan[entry.producer][entry.index];
        const auto& a = attempts[entry.producer][entry.index].completion;
        try {
            REQUIRE(entry.sequence == oracle.sequence + 1);
            REQUIRE(oracle.fresh(m) == *a->decision);
        } catch (...) { explain(seed, entry.producer, entry.index, m, a); throw; }
    }
    for (std::size_t p = 0; p < producers; ++p) {
        d::CommitSeq previous_fresh = 8;
        for (std::size_t i = 0; i < attempts_per_producer; ++i) {
            const auto& m = plan[p][i];
            const auto& a = attempts[p][i].completion;
            try {
                const auto& result = *a->decision;
                if (fresh_terminal(result)) {
                    // FIFO admission within one producer; all other relative
                    // producer ordering comes from actual commit sequence.
                    REQUIRE(*result.sequence > previous_fresh);
                    previous_fresh = *result.sequence;
                    const auto& r = oracle.receipts.at(m.request_id);
                    REQUIRE(r.mutation == m && r.sequence == *result.sequence && r.status == result.status);
                } else REQUIRE(oracle.known(m) == result);
            } catch (...) { explain(seed, p, i, m, a); throw; }
        }
    }
}

void verify_samples(std::uint64_t seed, const Samples& samples, const Oracle& oracle) {
    for (std::size_t r = 0; r < readers; ++r) {
        d::CommitSeq previous = 8;
        for (std::size_t i = 0; i < samples_per_reader; ++i) {
            const auto& sample = samples[r][i];
            try {
                const auto a = sample.account.observed_seq;
                const auto o = sample.outcome.observed_seq;
                const auto z = sample.status.sequence;
                // Three distinct native read calls, not one atomic multi-read
                // snapshot. Each must match its own observed sequence.
                // Earlier phases have fully completed all unique requests:
                // 13 distinct local IDs per producer + two shared IDs.
                // This proves samples span advancing histories, even if a
                // reader happens to run ahead of all current-phase writers.
                const auto phase = i / samples_per_phase;
                const auto lower = 8 + phase * (producers * (batch - 3) + 2);
                REQUIRE(a >= lower && a >= previous && o >= a && z >= o && z <= oracle.sequence);
                REQUIRE(sample.account.account_id == sample.requested_account &&
                        sample.account.balance == oracle.balance(sample.requested_account, a));
                REQUIRE(sample.outcome.request_id == sample.requested_id &&
                        sample.outcome.receipt == oracle.outcome(sample.requested_id, o));
                REQUIRE(sample.status == oracle.snapshot(z).info);
                previous = z;
            } catch (...) {
                std::cerr << "seed=" << seed << " reader=" << r << " sample=" << i
                          << " account=" << sample.requested_account
                          << " request=" << d::format_request_id(sample.requested_id)
                          << " observed account/outcome/status=" << sample.account.observed_seq
                          << '/' << sample.outcome.observed_seq << '/' << sample.status.sequence << '\n';
                throw;
            }
        }
    }
}

void run_seed(TestRoot& root, std::uint64_t seed) {
    const auto dir = root.next();
    Oracle oracle;
    auto init = SerialLedger::initialize(dir, supply);
    for (unsigned a = 1; a <= 4; ++a) {
        const auto c = create(2U * a - 1, a);
        REQUIRE(init.ledger->submit(c) == oracle.fresh(c));
        const auto f = transfer(2U * a, 0, a, 1000);
        REQUIRE(init.ledger->submit(f) == oracle.fresh(f));
    }
    REQUIRE(oracle.sequence == 8 && init.ledger->get_status() == oracle.info());

    auto worker = ConcurrentLedger::start(std::move(init.ledger), {{512, 16, 512}, 16, 2ms});
    const auto plan = make_plan(seed);
    Attempts attempts{};
    Samples samples{};
    std::array<std::exception_ptr, producers + readers> errors{};
    std::array<std::jthread, producers + readers> threads;
    std::latch launch(1);
    std::atomic<bool> abort_launch{false};
    std::barrier phase_gate(static_cast<std::ptrdiff_t>(producers + readers));

    auto produce = [&](std::size_t p) {
        launch.wait();
        if (abort_launch.load()) return;
        for (std::size_t phase = 0; phase < phases; ++phase) {
            phase_gate.arrive_and_wait();
            std::size_t current = phase * batch;
            try {
                std::array<std::future<Completion>, batch> futures;
                for (std::size_t i = 0; i < batch; ++i) {
                    current = phase * batch + i;
                    auto a = worker->try_submit(plan[p][current]);
                    REQUIRE(a.status == d::Status::ok && a.result.valid());
                    futures[i] = std::move(a.result);
                }
                for (std::size_t i = 0; i < batch; ++i) {
                    current = phase * batch + i;
                    REQUIRE(futures[i].wait_for(10s) == std::future_status::ready);
                    attempts[p][current].completion = futures[i].get();
                    REQUIRE(attempts[p][current].completion->kind == CompletionKind::response &&
                            attempts[p][current].completion->decision);
                }
            } catch (...) {
                errors[p] = std::current_exception();
                // Drop only at this phase's end barrier, so remaining
                // participants do not wait forever on a failed producer.
                phase_gate.arrive_and_drop();
                try { explain(seed, p, current, plan[p][current], attempts[p][current].completion); }
                catch (...) {} // diagnostic allocation cannot strand peers
                return;
            }
            phase_gate.arrive_and_wait();
        }
    };
    auto read = [&](std::size_t r) {
        launch.wait();
        if (abort_launch.load()) return;
        SplitMix64 rng(seed ^ (0xa0761d6478bd642fULL * (r + 1)));
        for (std::size_t phase = 0; phase < phases; ++phase) {
            phase_gate.arrive_and_wait();
            std::size_t current = phase * samples_per_phase;
            try {
                for (std::size_t i = 0; i < samples_per_phase; ++i) {
                    current = phase * samples_per_phase + i;
                    auto& sample = samples[r][current];
                    const std::array<d::AccountId, 10> choices{
                        0, 1, 2, 3, 4, 100 + phase, 200 + phase * 4,
                        200 + phase * 4 + 2, 300 + rng.pick(16), missing_account};
                    sample.requested_account = choices[static_cast<std::size_t>(rng.pick(choices.size()))];
                    switch (rng.pick(4)) {
                    case 0: sample.requested_id = rid(1 + rng.pick(8)); break;
                    case 1: sample.requested_id = rid(500 + phase * 2 + rng.pick(2)); break;
                    case 2:
                        sample.requested_id = plan[static_cast<std::size_t>(rng.pick(producers))]
                            [static_cast<std::size_t>(rng.pick(attempts_per_producer))].request_id;
                        break;
                    default: sample.requested_id = rid(missing_id); break;
                    }
                    sample.account = worker->get_account(sample.requested_account);
                    sample.outcome = worker->get_outcome(sample.requested_id);
                    sample.status = worker->get_status();
                }
            } catch (...) {
                errors[producers + r] = std::current_exception();
                phase_gate.arrive_and_drop();
                try { std::cerr << "seed=" << seed << " reader=" << r << " sample=" << current << '\n'; }
                catch (...) {}
                return;
            }
            phase_gate.arrive_and_wait();
        }
    };

    // No thread approaches the reusable phase barrier until all launches
    // succeed. Partial launch failure releases existing threads to exit.
    try {
        for (std::size_t p = 0; p < producers; ++p)
            threads[p] = std::jthread([&, p] { produce(p); });
        for (std::size_t r = 0; r < readers; ++r)
            threads[producers + r] = std::jthread([&, r] { read(r); });
    } catch (...) {
        abort_launch.store(true);
        launch.count_down();
        for (auto& t : threads) if (t.joinable()) t.join();
        throw;
    }
    launch.count_down();
    for (auto& t : threads) t.join();
    for (const auto& error : errors) if (error) std::rethrow_exception(error);

    verify_mutations(seed, plan, attempts, oracle);
    verify_samples(seed, samples, oracle);
    REQUIRE(worker->get_status() == oracle.info());
    REQUIRE(worker->queue_stats() == (QueueStats{0, 0, 0, true}));
    auto report = worker->shutdown();
    REQUIRE(worker->state() == RuntimeState::closed && !report.poisoned &&
            !report.worker_error && !report.close_error && report.cancelled_pending == 0);
    REQUIRE(fs::file_size(dir / "ledger.wal") == oracle.offset);

    // Independent check after actual native close and full semantic replay.
    auto reopened = SerialLedger::open_existing(dir);
    REQUIRE(!reopened.repaired_tail && reopened.scanned_size == oracle.offset &&
            reopened.valid_end == oracle.offset && reopened.ledger->get_status() == oracle.info());
    for (const auto& [account, expected] : oracle.accounts) {
        const auto got = reopened.ledger->get_account(account);
        REQUIRE(got.account_id == account && got.observed_seq == oracle.sequence && got.balance == expected);
    }
    REQUIRE(!reopened.ledger->get_account(missing_account).balance);
    for (const auto& [id, expected] : oracle.receipts) {
        const auto got = reopened.ledger->get_outcome(id);
        REQUIRE(got.request_id == id && got.observed_seq == oracle.sequence && got.receipt == expected);
    }
    REQUIRE(!reopened.ledger->get_outcome(rid(missing_id)).receipt);
    // Retry every actual input, including winning and losing payloads for
    // shared IDs. All must now be replay/conflict, no extra WAL records.
    for (std::size_t p = 0; p < producers; ++p) {
        for (std::size_t i = 0; i < attempts_per_producer; ++i) {
            try {
                REQUIRE(reopened.ledger->submit(plan[p][i]) == oracle.known(plan[p][i]));
            } catch (...) { explain(seed, p, i, plan[p][i], attempts[p][i].completion); throw; }
        }
    }
    REQUIRE(reopened.ledger->get_status() == oracle.info());
    reopened.ledger->close();
    REQUIRE(fs::file_size(dir / "ledger.wal") == oracle.offset);
    std::cout << "seed=" << seed << " attempts=" << producers * attempts_per_producer
              << " read_calls=" << readers * samples_per_reader * 3
              << " fresh=" << oracle.sequence - 8 << " exact native reopen/retry passed\n";
}
} // namespace

int main() {
    try {
        TestRoot root;
        for (const auto seed : seeds) run_seed(root, seed);
        std::cout << "bounded concurrent property passed (not power loss)\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "concurrent property failed: " << e.what() << '\n';
        return 1;
    }
}
