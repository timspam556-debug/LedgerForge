#include "ledgerforge/engine/serial_ledger.hpp"
#include "ledgerforge/storage/recovery.hpp"
#include "fault_file_ops.hpp"

#include <array>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace ledgerforge::storage {
struct JournalTestAccess {
    static std::unique_ptr<Journal> make(LedgerLock&& lock, std::unique_ptr<FileOps> file,
        JournalLimits limits, const std::filesystem::path& directory) {
        return std::unique_ptr<Journal>(new Journal(
            std::move(lock), std::move(file), limits, directory));
    }
};
}
namespace ledgerforge::engine {
struct SerialLedgerTestAccess {
    static std::unique_ptr<SerialLedger> make(std::unique_ptr<storage::Journal> journal,
                                             domain::Limits limits) {
        auto recovered = storage::RecoveryScanner::recover(*journal, limits);
        auto result = std::unique_ptr<SerialLedger>(new SerialLedger);
        result->adopt_ready(std::move(journal), std::move(recovered.ledger));
        return result;
    }
};
}
using namespace ledgerforge::engine;
using namespace ledgerforge::storage;
using namespace ledgerforge::test_support;
namespace d = ledgerforge::domain;
namespace fs = std::filesystem;

namespace {
using Bytes = std::vector<std::byte>;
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
                ("ledgerforge-group-" + std::to_string(token) + "-" + std::to_string(i));
            if (fs::create_directory(dir)) { root_ = std::move(dir); return; }
        }
        throw std::runtime_error("cannot create isolated group test root");
    }
    ~TestRoot() noexcept { std::error_code ec; fs::remove_all(root_, ec); }
    TestRoot(const TestRoot&) = delete;
    TestRoot& operator=(const TestRoot&) = delete;
    fs::path next() { return root_ / std::to_string(next_++); }
private:
    fs::path root_;
    unsigned next_ = 0;
};
d::RequestId id(unsigned n) {
    d::RequestId x{};
    x[0] = static_cast<std::byte>(n & 0xffU);
    return x;
}
d::Mutation create(unsigned n, d::AccountId account) { return {id(n), d::CreateAccount{account}}; }
d::Mutation transfer(unsigned n, d::AccountId from, d::AccountId to, d::Amount amount) {
    return {id(n), d::Transfer{from, to, amount}};
}
void decision(const d::Decision& actual, d::Status status, std::optional<d::CommitSeq> sequence,
              bool replayed = false) {
    REQUIRE(actual == (d::Decision{status, sequence, replayed, false}));
}
void receipt(const SerialLedger& ledger, const d::Mutation& m, d::Status status,
             d::CommitSeq seq, d::CommitSeq observed) {
    const auto got = ledger.get_outcome(m.request_id);
    REQUIRE(got.request_id == m.request_id && got.observed_seq == observed &&
            got.receipt == (d::Receipt{m, status, seq}));
}

const auto c1 = create(1, 7);
const auto r2 = transfer(2, 7, 0, 10);
const auto f3 = transfer(3, 0, 7, 100);
const auto r4 = transfer(4, 7, 0, 400);
const auto f5 = transfer(5, 0, 7, 400);
const auto t6 = transfer(6, 7, 0, 20);
const auto c7 = create(7, 8);
const std::array group_jobs{c1, r4, f5, r4, transfer(4, 7, 0, 1),
                            t6, t6, c7, create(0, 9)};
constexpr std::uint64_t prior_bytes = 252;
constexpr std::size_t group_bytes = 76U * 3U + 60U;

void add(Bytes& result, const WalRecord& record) {
    const auto encoded = encode_wal_frame(record);
    REQUIRE(encoded.ok());
    const auto v = encoded.frame.view();
    result.insert(result.end(), v.begin(), v.end());
}
Bytes prefix() {
    Bytes out;
    add(out, {0, WalGenesis{1000}});
    add(out, {1, WalCreate{id(1), WalOutcome::applied, 7}});
    add(out, {2, WalTransfer{id(2), WalOutcome::insufficient_funds, 7, 0, 10}});
    add(out, {3, WalTransfer{id(3), WalOutcome::applied, 0, 7, 100}});
    REQUIRE(out.size() == prior_bytes);
    return out;
}
Bytes suffix() {
    Bytes out;
    add(out, {4, WalTransfer{id(4), WalOutcome::insufficient_funds, 7, 0, 400}});
    add(out, {5, WalTransfer{id(5), WalOutcome::applied, 0, 7, 400}});
    add(out, {6, WalTransfer{id(6), WalOutcome::applied, 7, 0, 20}});
    add(out, {7, WalCreate{id(7), WalOutcome::applied, 8}});
    REQUIRE(out.size() == group_bytes);
    return out;
}
Bytes raw(const fs::path& dir) {
    auto lock = LedgerLock::acquire(dir);
    auto file = DurableFile::open_existing(dir / "ledger.wal");
    REQUIRE(file.size() < 1024U * 1024U);
    Bytes bytes(static_cast<std::size_t>(file.size()));
    const auto read = file.read_exact(0, bytes);
    REQUIRE(read.bytes_read == bytes.size() && !read.eof);
    return bytes;
}
bool busy(const fs::path& dir) {
    try { (void)LedgerLock::acquire(dir); } catch (const LedgerLockBusy&) { return true; }
    return false;
}
void state_at(const SerialLedger& ledger, std::size_t completed) {
    REQUIRE(completed <= 4);
    const auto seq = 3 + completed;
    // r4 rejection; f5 transfers 400; t6 transfers 20 back; c7 creates 8.
    const d::Amount treasury = completed < 2 ? 900 : completed == 2 ? 500 : 520;
    const d::Amount user = 1000 - treasury;
    REQUIRE(ledger.get_account(0).balance == treasury && ledger.get_account(7).balance == user);
    REQUIRE(ledger.get_account(0).observed_seq == seq && ledger.get_account(7).observed_seq == seq);
    REQUIRE(ledger.get_status() == (d::LedgerInfo{1000, seq, completed == 4 ? 3U : 2U, seq}));
    receipt(ledger, c1, d::Status::applied, 1, seq);
    receipt(ledger, r2, d::Status::insufficient_funds, 2, seq);
    receipt(ledger, f3, d::Status::applied, 3, seq);
    const std::array requests{r4, f5, t6, c7};
    for (std::size_t i = 0; i < requests.size(); ++i) {
        if (i < completed) receipt(ledger, requests[i],
            i == 0 ? d::Status::insufficient_funds : d::Status::applied, i + 4, seq);
        else REQUIRE(!ledger.get_outcome(requests[i].request_id).receipt);
    }
    if (completed == 4) REQUIRE(ledger.get_account(8).balance == 0);
    else REQUIRE(!ledger.get_account(8).balance);
}
fs::path fixture(TestRoot& root, SerialLimits limits = {}) {
    auto dir = root.next();
    auto init = SerialLedger::initialize(dir, 1000, limits);
    decision(init.ledger->submit(c1), d::Status::applied, 1);
    decision(init.ledger->submit(r2), d::Status::insufficient_funds, 2);
    decision(init.ledger->submit(f3), d::Status::applied, 3);
    state_at(*init.ledger, 0);
    init.ledger->close();
    dir = fs::canonical(dir);
    REQUIRE(raw(dir) == prefix());
    return dir;
}
struct Instrumented {
    std::shared_ptr<FaultScriptState> plan;
    std::unique_ptr<SerialLedger> ledger;
    std::size_t recovery_count{};
};
Instrumented reopen(const fs::path& dir, std::span<const FaultStep> script = {},
                    SerialLimits limits = {}) {
    auto plan = std::make_shared<FaultScriptState>(script);
    auto lock = LedgerLock::acquire(dir);
    auto file = std::make_unique<NativeFileOps>(DurableFile::open_existing(dir / "ledger.wal"));
    auto adapter = std::make_unique<FaultFileOps>(std::move(file), plan);
    auto journal = JournalTestAccess::make(std::move(lock), std::move(adapter),
                                          limits.journal_limits, dir);
    auto ledger = SerialLedgerTestAccess::make(std::move(journal), limits.domain_limits);
    REQUIRE(ledger->state() == SerialState::ready && busy(dir));
    state_at(*ledger, 0);
    REQUIRE(!plan->trace().empty() && plan->trace().back().op == FileOp::sync);
    return {plan, std::move(ledger), plan->trace().size()};
}
void results(const GroupResult& actual, std::size_t already) {
    REQUIRE(actual.size() == group_jobs.size() && actual.view().size() == group_jobs.size());
    const auto v = actual.view();
    decision(v[0], d::Status::applied, 1, true);
    decision(v[1], d::Status::insufficient_funds, 4, already >= 1);
    decision(v[2], d::Status::applied, 5, already >= 2);
    decision(v[3], d::Status::insufficient_funds, 4, true);
    decision(v[4], d::Status::id_conflict, 4);
    decision(v[5], d::Status::applied, 6, already >= 3);
    decision(v[6], d::Status::applied, 6, true);
    decision(v[7], d::Status::applied, 7, already >= 4);
    decision(v[8], d::Status::invalid_request, {});
}
void close_only(Instrumented& run, const fs::path& dir) {
    const auto n = run.plan->trace().size();
    REQUIRE(busy(dir));
    run.ledger->close();
    REQUIRE(run.ledger->state() == SerialState::closed && run.plan->script_complete());
    REQUIRE(run.plan->trace().size() == n + 1 &&
            run.plan->trace().back().op == FileOp::close &&
            run.plan->trace().back().outcome == TraceOutcome::forwarded &&
            run.plan->trace().back().delegate_completed);
    run.ledger->close();
    REQUIRE(run.plan->trace().size() == n + 1 && !busy(dir));
}
using Trace = std::vector<FaultTraceEvent>;
Trace baseline(TestRoot& root) {
    const auto dir = fixture(root);
    auto run = reopen(dir);
    const auto result = run.ledger->submit_group(group_jobs);
    results(result, 0);
    state_at(*run.ledger, 4);
    auto trace = run.plan->trace().subspan(run.recovery_count);
    REQUIRE(trace.size() == 4 && trace[0].op == FileOp::size && trace[1].op == FileOp::size &&
            trace[2].op == FileOp::write && trace[3].op == FileOp::sync);
    REQUIRE(trace[0].size_result == prior_bytes && trace[1].size_result == prior_bytes);
    REQUIRE(trace[2].offset == prior_bytes && trace[2].count == group_bytes &&
            trace[2].transferred == group_bytes);
    for (std::size_t i = 0; i < trace.size(); ++i) {
        REQUIRE(trace[i].ordinal == run.recovery_count + i + 1 &&
                trace[i].outcome == TraceOutcome::forwarded && trace[i].delegate_completed &&
                !trace[i].error);
    }
    Trace saved(trace.begin(), trace.end());
    const auto n = run.plan->trace().size();
    results(run.ledger->submit_group(group_jobs), 4);
    REQUIRE(run.plan->trace().size() == n); // Every job now nonfresh.
    close_only(run, dir);
    auto expected = prefix();
    const auto tail = suffix();
    expected.insert(expected.end(), tail.begin(), tail.end());
    REQUIRE(raw(dir) == expected);
    auto native = SerialLedger::open_existing(dir);
    state_at(*native.ledger, 4);
    results(native.ledger->submit_group(group_jobs), 4);
    native.ledger->close();
    REQUIRE(raw(dir) == expected);
    return saved;
}
void test_order() { TestRoot root; (void)baseline(root); }

void test_caps() {
    TestRoot root;
    {
        SerialLimits limits{};
        limits.journal_limits.max_wal_bytes = prior_bytes + 60;
        const auto dir = fixture(root, limits);
        auto run = reopen(dir, {}, limits);
        const auto fit = create(12, 8);
        const std::array jobs{t6, fit, c7, fit, transfer(12, 0, 7, 3), t6};
        const auto v = run.ledger->submit_group(jobs);
        REQUIRE(v.size() == jobs.size());
        decision(v.view()[0], d::Status::capacity, {});
        decision(v.view()[1], d::Status::applied, 4);
        decision(v.view()[2], d::Status::capacity, {});
        decision(v.view()[3], d::Status::applied, 4, true);
        decision(v.view()[4], d::Status::id_conflict, 4);
        decision(v.view()[5], d::Status::capacity, {});
        REQUIRE(run.ledger->get_status() == (d::LedgerInfo{1000, 4, 3, 4}));
        REQUIRE(!run.ledger->get_outcome(t6.request_id).receipt && run.ledger->get_account(8).balance == 0);
        const auto calls = run.plan->trace().subspan(run.recovery_count);
        REQUIRE(calls.size() == 4 && calls[2].op == FileOp::write &&
                calls[2].offset == prior_bytes && calls[2].count == 60 &&
                calls[3].op == FileOp::sync);
        const auto n = run.plan->trace().size();
        const auto retry = run.ledger->submit_group(jobs);
        decision(retry.view()[0], d::Status::capacity, {});
        decision(retry.view()[1], d::Status::applied, 4, true);
        REQUIRE(run.plan->trace().size() == n);
        close_only(run, dir);
        auto expected = prefix();
        add(expected, {4, WalCreate{id(12), WalOutcome::applied, 8}});
        REQUIRE(raw(dir) == expected);
        auto native = SerialLedger::open_existing(dir, limits);
        receipt(*native.ledger, fit, d::Status::applied, 4, 4);
        REQUIRE(!native.ledger->get_outcome(t6.request_id).receipt);
        native.ledger->close();
    }
    {
        SerialLimits limits{};
        limits.domain_limits.max_mutations = 4;
        const auto dir = fixture(root, limits);
        auto run = reopen(dir, {}, limits);
        const std::array jobs{t6, c7, t6, c7};
        const auto v = run.ledger->submit_group(jobs);
        decision(v.view()[0], d::Status::applied, 4);
        decision(v.view()[1], d::Status::capacity, {});
        decision(v.view()[2], d::Status::applied, 4, true);
        decision(v.view()[3], d::Status::capacity, {});
        REQUIRE(run.plan->trace().size() == run.recovery_count + 4);
        REQUIRE(run.ledger->get_status() == (d::LedgerInfo{1000, 4, 2, 4}));
        close_only(run, dir);
        auto expected = prefix();
        add(expected, {4, WalTransfer{id(6), WalOutcome::applied, 7, 0, 20}});
        REQUIRE(raw(dir) == expected);
    }
    {
        SerialLimits limits{};
        limits.domain_limits.max_accounts = 2;
        const auto dir = fixture(root, limits);
        auto run = reopen(dir, {}, limits);
        const std::array jobs{c7, t6, c7};
        const auto v = run.ledger->submit_group(jobs);
        decision(v.view()[0], d::Status::capacity, {});
        decision(v.view()[1], d::Status::applied, 4);
        decision(v.view()[2], d::Status::capacity, {});
        REQUIRE(run.plan->trace().size() == run.recovery_count + 4);
        close_only(run, dir);
    }
}

template<class E> void throws(auto&& action) {
    try { action(); } catch (const FaultScriptError&) { throw; }
    catch (const E&) { return; }
    throw std::runtime_error("expected group rejection");
}
void test_bounds() {
    TestRoot root;
    for (const std::size_t max : {std::size_t{3}, serial_max_group_jobs}) {
        SerialLimits limits{};
        limits.journal_limits.max_group_records = max;
        const auto dir = fixture(root, limits);
        auto run = reopen(dir, {}, limits);
        const auto n = run.plan->trace().size();
        std::array<d::Mutation, serial_max_group_jobs + 1> repeated{};
        repeated.fill(c1);
        repeated[0] = t6; // Invalid-count group would otherwise have effects.
        throws<std::invalid_argument>([&] { (void)run.ledger->submit_group(
            std::span<const d::Mutation>(repeated).first(max + 1)); });
        throws<std::invalid_argument>([&] { (void)run.ledger->submit_group({}); });
        REQUIRE(run.plan->trace().size() == n && run.ledger->state() == SerialState::ready);
        state_at(*run.ledger, 0);
        repeated[0] = c1;
        const auto all = run.ledger->submit_group(std::span<const d::Mutation>(repeated).first(max));
        REQUIRE(all.size() == max);
        for (const auto& v : all.view()) decision(v, d::Status::applied, 1, true);
        REQUIRE(run.plan->trace().size() == n);
        close_only(run, dir);
        REQUIRE(raw(dir) == prefix());
    }
    // Maximum actual fresh workload: 64 independent accounts, one write/flush.
    const auto dir = fixture(root);
    auto run = reopen(dir);
    std::array<d::Mutation, serial_max_group_jobs> requests{};
    for (std::size_t i = 0; i < requests.size(); ++i)
        requests[i] = create(static_cast<unsigned>(20 + i), 20 + i);
    const auto returned = run.ledger->submit_group(requests);
    REQUIRE(returned.size() == requests.size());
    for (std::size_t i = 0; i < requests.size(); ++i)
        decision(returned.view()[i], d::Status::applied, 4 + i);
    REQUIRE(run.ledger->get_status() == (d::LedgerInfo{1000, 67, 66, 67}));
    const auto trace = run.plan->trace().subspan(run.recovery_count);
    REQUIRE(trace.size() == 4 && trace[2].op == FileOp::write &&
            trace[2].offset == prior_bytes && trace[2].count == requests.size() * 60 &&
            trace[3].op == FileOp::sync);
    close_only(run, dir);
    auto expected = prefix();
    for (std::size_t i = 0; i < requests.size(); ++i)
        add(expected, {4 + i, WalCreate{requests[i].request_id, WalOutcome::applied, 20 + i}});
    REQUIRE(raw(dir) == expected);
    auto native = SerialLedger::open_existing(dir);
    REQUIRE(native.ledger->get_status() == (d::LedgerInfo{1000, 67, 66, 67}));
    native.ledger->close();
}

const auto error_code = std::make_error_code(std::errc::no_space_on_device);
void check_reopen(const fs::path& dir, std::size_t present) {
    auto expected = prefix();
    const auto pending = suffix();
    expected.insert(expected.end(), pending.begin(), pending.begin() + static_cast<std::ptrdiff_t>(present));
    REQUIRE(raw(dir) == expected);
    std::size_t complete = 0;
    std::size_t valid = 0;
    for (const auto length : {76U, 76U, 76U, 60U}) {
        if (present - valid < length) break;
        valid += length;
        ++complete;
    }
    auto native = SerialLedger::open_existing(dir);
    REQUIRE(native.scanned_size == prior_bytes + present && native.valid_end == prior_bytes + valid &&
            native.repaired_tail == (valid != present));
    state_at(*native.ledger, complete);
    results(native.ledger->submit_group(group_jobs), complete);
    state_at(*native.ledger, 4);
    results(native.ledger->submit_group(group_jobs), 4);
    native.ledger->close();
    expected = prefix();
    expected.insert(expected.end(), pending.begin(), pending.end());
    REQUIRE(raw(dir) == expected);
}
void fault_case(TestRoot& root, const Trace& baseline_calls, std::size_t index,
                FaultEffect effect, std::size_t partial = 0) {
    const auto dir = fixture(root);
    const auto& want = baseline_calls.at(index);
    const std::array script{FaultStep{want.ordinal, want.op, effect, partial, error_code, {}}};
    auto run = reopen(dir, script);
    REQUIRE(run.recovery_count + 1 == baseline_calls.front().ordinal);
    std::optional<GroupResult> response;
    bool caught = false;
    try { response = run.ledger->submit_group(group_jobs); }
    catch (const std::system_error& error) { REQUIRE(error.code() == error_code); caught = true; }
    REQUIRE(caught && !response && run.plan->script_complete() &&
            run.ledger->state() == SerialState::poisoned);
    const auto trace = run.plan->trace();
    REQUIRE(trace.size() == want.ordinal);
    for (std::size_t i = 0; i < index; ++i) {
        const auto& got = trace[run.recovery_count + i];
        const auto& expected = baseline_calls[i];
        REQUIRE(got.ordinal == expected.ordinal && got.op == expected.op &&
                got.offset == expected.offset && got.count == expected.count &&
                got.transferred == expected.transferred && got.size_result == expected.size_result &&
                got.delegate_completed && got.outcome == TraceOutcome::forwarded && !got.error);
    }
    const auto& got = trace.back();
    REQUIRE(got.ordinal == want.ordinal && got.op == want.op && got.offset == want.offset &&
            got.count == want.count && got.scripted_effect == effect && got.error == error_code &&
            got.outcome == TraceOutcome::injected_failure &&
            got.delegate_completed == (effect != FaultEffect::before));
    std::size_t present = 0;
    if (got.op == FileOp::write) {
        present = effect == FaultEffect::before ? 0 :
            effect == FaultEffect::after_prefix ? partial : group_bytes;
        REQUIRE(got.transferred == present);
    } else if (got.op == FileOp::sync) present = group_bytes;
    else {
        REQUIRE(got.op == FileOp::size);
        if (effect == FaultEffect::after_full) REQUIRE(got.size_result == prior_bytes);
        else REQUIRE(!got.size_result);
    }
    const auto n = trace.size();
    throws<std::logic_error>([&] { (void)run.ledger->submit_group(group_jobs); });
    throws<std::logic_error>([&] { (void)run.ledger->submit(c1); });
    throws<std::logic_error>([&] { (void)run.ledger->get_status(); });
    throws<std::logic_error>([&] { (void)run.ledger->get_outcome(id(1)); });
    throws<std::logic_error>([&] { (void)run.ledger->get_account(7); });
    REQUIRE(run.plan->trace().size() == n);
    close_only(run, dir);
    // Actual bytes, same process/page-cache model; not arbitrary power loss.
    check_reopen(dir, present);
}
void test_faults() {
    TestRoot root;
    const auto calls = baseline(root);
    for (std::size_t i = 0; i < 4; ++i)
        for (const auto effect : {FaultEffect::before, FaultEffect::after_full})
            fault_case(root, calls, i, effect);
    // Real partial group writes spanning multiple complete and incomplete
    // records. Boundary cases have clean complete prefix; no torn repair.
    for (const auto partial : {std::size_t{1}, std::size_t{75}, std::size_t{76},
            std::size_t{77}, std::size_t{152}, std::size_t{153},
            std::size_t{228}, group_bytes - 1})
        fault_case(root, calls, 2, FaultEffect::after_prefix, partial);
}
}

int main(int argc, char** argv) {
    try {
        REQUIRE(argc == 2);
        const std::string_view test(argv[1]);
        if (test == "order") test_order();
        else if (test == "caps") test_caps();
        else if (test == "bounds") test_bounds();
        else if (test == "faults") test_faults();
        else throw std::runtime_error("unknown serial group test");
        std::cout << test << ": passed (native group commit; not power-loss proof)\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "serial group test failed: " << e.what() << '\n';
        return 1;
    }
}
