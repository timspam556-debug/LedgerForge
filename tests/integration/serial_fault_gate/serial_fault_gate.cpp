#include "ledgerforge/engine/serial_ledger.hpp"
#include "ledgerforge/storage/recovery.hpp"
#include "fault_file_ops.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <iostream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace ledgerforge::storage {
// Dedicated test executable; native lock and scanner are still mandatory.
struct JournalTestAccess {
    static std::unique_ptr<Journal> make(LedgerLock&& lock,
        std::unique_ptr<FileOps> file, JournalLimits limits,
        const std::filesystem::path& directory) {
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
const auto fault_code = std::make_error_code(std::errc::no_space_on_device);
void check(bool value, const char* expr, int line) {
    if (!value) throw std::runtime_error(std::string("line ") + std::to_string(line) + ": " + expr);
}
#define REQUIRE(expr) check(static_cast<bool>(expr), #expr, __LINE__)

class TestRoot {
public:
    TestRoot() {
        const auto suffix = std::chrono::steady_clock::now().time_since_epoch().count();
        for (int attempt = 0; attempt < 100; ++attempt) {
            auto path = fs::temp_directory_path() /
                ("ledgerforge-serial-fault-" + std::to_string(suffix) + "-" + std::to_string(attempt));
            if (fs::create_directory(path)) { root_ = std::move(path); return; }
        }
        throw std::runtime_error("could not create isolated test root");
    }
    ~TestRoot() noexcept { std::error_code ec; fs::remove_all(root_, ec); }
    TestRoot(const TestRoot&) = delete;
    TestRoot& operator=(const TestRoot&) = delete;
    fs::path next() { return root_ / ("case-" + std::to_string(next_++)); }
private:
    fs::path root_;
    unsigned next_ = 0;
};

d::RequestId id(unsigned n) {
    d::RequestId out{};
    out[0] = static_cast<std::byte>(n & 0xffU);
    out[1] = static_cast<std::byte>((n >> 8U) & 0xffU);
    return out;
}
const d::Mutation create{id(1), d::CreateAccount{7}};
const d::Mutation old_reject{id(2), d::Transfer{7, 0, 10}};
const d::Mutation fund{id(3), d::Transfer{0, 7, 100}};
const d::Mutation applied{id(4), d::Transfer{7, 0, 5}};
const d::Mutation rejected{id(4), d::Transfer{7, 0, 200}};
constexpr std::uint64_t prefix_size = 252;

Bytes encode(const WalRecord& record) {
    const auto encoded = encode_wal_frame(record);
    REQUIRE(encoded.ok());
    return {encoded.frame.view().begin(), encoded.frame.view().end()};
}
void append(Bytes& target, const Bytes& source) {
    target.insert(target.end(), source.begin(), source.end());
}
Bytes expected_prefix() {
    auto result = encode({0, WalGenesis{1000}});
    append(result, encode({1, WalCreate{id(1), WalOutcome::applied, 7}}));
    append(result, encode({2, WalTransfer{id(2), WalOutcome::insufficient_funds, 7, 0, 10}}));
    append(result, encode({3, WalTransfer{id(3), WalOutcome::applied, 0, 7, 100}}));
    REQUIRE(result.size() == prefix_size);
    return result;
}
Bytes pending_bytes(bool reject) {
    return encode({4, WalTransfer{id(4), reject ? WalOutcome::insufficient_funds : WalOutcome::applied,
                                 7, 0, reject ? 200U : 5U}});
}
Bytes read_native(const fs::path& directory) {
    auto lock = LedgerLock::acquire(directory);
    auto file = DurableFile::open_existing(directory / "ledger.wal");
    REQUIRE(file.size() < 1024U * 1024U);
    Bytes bytes(static_cast<std::size_t>(file.size()));
    const auto r = file.read_exact(0, bytes);
    REQUIRE(r.bytes_read == bytes.size() && !r.eof);
    return bytes;
}
bool lock_busy(const fs::path& directory) {
    try { (void)LedgerLock::acquire(directory); }
    catch (const LedgerLockBusy&) { return true; }
    return false;
}
void decision(const d::Decision& got, d::Status status,
              std::optional<d::CommitSeq> sequence, bool replay = false) {
    REQUIRE(got.status == status && got.sequence == sequence &&
            got.replayed == replay && !got.needs_record);
}
void receipt(const SerialLedger& ledger, const d::Mutation& m, d::Status status,
             d::CommitSeq seq, d::CommitSeq observed) {
    const auto got = ledger.get_outcome(m.request_id);
    REQUIRE(got.request_id == m.request_id && got.observed_seq == observed);
    REQUIRE(got.receipt && *got.receipt == (d::Receipt{m, status, seq}));
}
void balances(const SerialLedger& ledger, d::CommitSeq seq, d::Amount treasury, d::Amount user) {
    const auto info = ledger.get_status();
    REQUIRE(info == (d::LedgerInfo{1000, seq, 2, static_cast<std::size_t>(seq)}));
    const auto a = ledger.get_account(0);
    const auto b = ledger.get_account(7);
    REQUIRE(a.account_id == 0 && b.account_id == 7 &&
            a.observed_seq == seq && b.observed_seq == seq &&
            a.balance == treasury && b.balance == user && treasury + user == info.supply);
    receipt(ledger, create, d::Status::applied, 1, seq);
    receipt(ledger, old_reject, d::Status::insufficient_funds, 2, seq);
    receipt(ledger, fund, d::Status::applied, 3, seq);
}
fs::path make_fixture(TestRoot& root, SerialLimits limits = {}) {
    auto directory = root.next();
    {
        auto initialized = SerialLedger::initialize(directory, 1000, limits);
        auto& ledger = *initialized.ledger;
        decision(ledger.submit(create), d::Status::applied, 1);
        decision(ledger.submit(old_reject), d::Status::insufficient_funds, 2);
        decision(ledger.submit(fund), d::Status::applied, 3);
        balances(ledger, 3, 900, 100);
        ledger.close();
        REQUIRE(ledger.state() == SerialState::closed);
    }
    directory = fs::canonical(directory);
    REQUIRE(read_native(directory) == expected_prefix());
    return directory;
}
struct Instrumented {
    std::shared_ptr<FaultScriptState> script;
    std::unique_ptr<SerialLedger> ledger;
    std::size_t recovery_calls{};
};
Instrumented reopen_faulted(const fs::path& dir, std::span<const FaultStep> plan,
                            SerialLimits limits = {}) {
    auto state = std::make_shared<FaultScriptState>(plan);
    auto lock = LedgerLock::acquire(dir);
    auto file = std::make_unique<NativeFileOps>(DurableFile::open_existing(dir / "ledger.wal"));
    auto wrapper = std::make_unique<FaultFileOps>(std::move(file), state);
    auto journal = JournalTestAccess::make(std::move(lock), std::move(wrapper),
                                           limits.journal_limits, dir);
    auto ledger = SerialLedgerTestAccess::make(std::move(journal), limits.domain_limits);
    REQUIRE(ledger->state() == SerialState::ready && lock_busy(dir));
    balances(*ledger, 3, 900, 100);
    const auto trace = state->trace();
    REQUIRE(!trace.empty() && trace.back().op == FileOp::sync);
    for (std::size_t i = 0; i < trace.size(); ++i) {
        REQUIRE(trace[i].ordinal == i + 1 && trace[i].outcome == TraceOutcome::forwarded &&
                trace[i].delegate_completed && !trace[i].scripted_effect && !trace[i].error);
    }
    return {state, std::move(ledger), trace.size()};
}
void expect_logic(auto&& action) {
    try { action(); }
    catch (const FaultScriptError&) { throw; }
    catch (const std::logic_error&) { return; }
    throw std::runtime_error("expected poisoned coordinator rejection");
}
void no_extra_calls(Instrumented& run) {
    auto& ledger = *run.ledger;
    REQUIRE(ledger.state() == SerialState::poisoned);
    const auto n = run.script->trace().size();
    expect_logic([&] { (void)ledger.submit(applied); });
    expect_logic([&] { (void)ledger.submit(create); });
    expect_logic([&] { (void)ledger.get_account(7); });
    expect_logic([&] { (void)ledger.get_outcome(id(1)); });
    expect_logic([&] { (void)ledger.get_status(); });
    REQUIRE(run.script->trace().size() == n && run.script->script_complete());
}
void close_only(Instrumented& run, const fs::path& dir) {
    const auto before = run.script->trace().size();
    REQUIRE(lock_busy(dir));
    run.ledger->close();
    REQUIRE(run.ledger->state() == SerialState::closed);
    const auto trace = run.script->trace();
    REQUIRE(trace.size() == before + 1 && trace.back().ordinal == before + 1 &&
            trace.back().op == FileOp::close && trace.back().outcome == TraceOutcome::forwarded &&
            trace.back().delegate_completed && !trace.back().error);
    run.ledger->close();
    REQUIRE(run.script->trace().size() == before + 1 && run.script->script_complete());
    REQUIRE(!lock_busy(dir));
}

struct Baseline { std::size_t recovery_calls{}; std::vector<FaultTraceEvent> calls; };
Baseline successful_baseline(TestRoot& root, bool reject) {
    const auto dir = make_fixture(root);
    auto run = reopen_faulted(dir, {});
    const auto& m = reject ? rejected : applied;
    const auto status = reject ? d::Status::insufficient_funds : d::Status::applied;
    decision(run.ledger->submit(m), status, 4);
    balances(*run.ledger, 4, reject ? 900 : 905, reject ? 100 : 95);
    receipt(*run.ledger, m, status, 4, 4);
    const auto trace = run.script->trace();
    REQUIRE(trace.size() == run.recovery_calls + 4);
    const auto calls = trace.subspan(run.recovery_calls);
    REQUIRE(calls[0].op == FileOp::size && calls[1].op == FileOp::size &&
            calls[2].op == FileOp::write && calls[3].op == FileOp::sync);
    REQUIRE(calls[0].size_result == prefix_size && calls[1].size_result == prefix_size);
    REQUIRE(calls[2].offset == prefix_size && calls[2].count == pending_bytes(reject).size() &&
            calls[2].transferred == calls[2].count);
    for (std::size_t i = 0; i < calls.size(); ++i) {
        REQUIRE(calls[i].ordinal == run.recovery_calls + i + 1 &&
                calls[i].outcome == TraceOutcome::forwarded && calls[i].delegate_completed &&
                !calls[i].scripted_effect && !calls[i].error);
    }
    Baseline baseline{run.recovery_calls, {calls.begin(), calls.end()}};
    close_only(run, dir);
    auto expected = expected_prefix();
    append(expected, pending_bytes(reject));
    REQUIRE(read_native(dir) == expected);
    return baseline;
}

void native_reopen(const fs::path& dir, bool reject, std::size_t present) {
    const auto& m = reject ? rejected : applied;
    const auto status = reject ? d::Status::insufficient_funds : d::Status::applied;
    const auto frame = pending_bytes(reject);
    auto expected = expected_prefix();
    expected.insert(expected.end(), frame.begin(), frame.begin() + static_cast<std::ptrdiff_t>(present));
    REQUIRE(read_native(dir) == expected);
    const bool full = present == frame.size();
    const bool torn = present != 0 && !full;
    auto reopened = SerialLedger::open_existing(dir);
    REQUIRE(reopened.scanned_size == expected.size() && reopened.repaired_tail == torn &&
            reopened.valid_end == prefix_size + (full ? frame.size() : 0));
    auto& ledger = *reopened.ledger;
    balances(ledger, full ? 4 : 3, full && !reject ? 905 : 900, full && !reject ? 95 : 100);
    if (full) receipt(ledger, m, status, 4, 4);
    else REQUIRE(!ledger.get_outcome(m.request_id).receipt);
    decision(ledger.submit(m), status, 4, full);
    decision(ledger.submit(m), status, 4, true);
    receipt(ledger, m, status, 4, 4);
    balances(ledger, 4, reject ? 900 : 905, reject ? 100 : 95);
    // Prior rejected request remains sticky despite later sufficient funds.
    decision(ledger.submit(old_reject), d::Status::insufficient_funds, 2, true);
    ledger.close();
    expected = expected_prefix();
    append(expected, frame);
    REQUIRE(read_native(dir) == expected);
    if (reject) {
        // Fresh rejection must stay sticky after the account receives funds.
        auto again = SerialLedger::open_existing(dir);
        const d::Mutation extra{id(5), d::Transfer{0, 7, 200}};
        decision(again.ledger->submit(extra), d::Status::applied, 5);
        decision(again.ledger->submit(m), status, 4, true);
        receipt(*again.ledger, m, status, 4, 5);
        balances(*again.ledger, 5, 700, 300);
        again.ledger->close();
        auto final = SerialLedger::open_existing(dir);
        receipt(*final.ledger, m, status, 4, 5);
        balances(*final.ledger, 5, 700, 300);
        final.ledger->close();
    }
}

void fault_case(TestRoot& root, bool reject, const Baseline& baseline,
                std::size_t call, FaultEffect effect, std::size_t prefix = 0) {
    const auto dir = make_fixture(root);
    const auto expected_call = baseline.calls.at(call);
    const std::array plan{FaultStep{expected_call.ordinal, expected_call.op, effect, prefix, fault_code, {}}};
    auto run = reopen_faulted(dir, plan);
    REQUIRE(run.recovery_calls == baseline.recovery_calls);
    std::optional<d::Decision> response;
    bool caught = false;
    try { response = run.ledger->submit(reject ? rejected : applied); }
    catch (const std::system_error& error) { REQUIRE(error.code() == fault_code); caught = true; }
    REQUIRE(caught && !response && run.script->script_complete());
    const auto trace = run.script->trace();
    REQUIRE(trace.size() == expected_call.ordinal);
    // Every preceding operation really completed normally; no skipped
    // write/sync or mismatched script can make this gate pass.
    for (std::size_t i = 0; i < call; ++i) {
        const auto& actual = trace[baseline.recovery_calls + i];
        const auto& expected = baseline.calls[i];
        REQUIRE(actual.ordinal == expected.ordinal && actual.op == expected.op &&
                actual.offset == expected.offset && actual.count == expected.count &&
                actual.size_result == expected.size_result && actual.transferred == expected.transferred &&
                actual.outcome == TraceOutcome::forwarded && actual.delegate_completed && !actual.error);
    }
    const auto& actual = trace.back();
    REQUIRE(actual.ordinal == expected_call.ordinal && actual.op == expected_call.op &&
            actual.offset == expected_call.offset && actual.count == expected_call.count &&
            actual.scripted_effect == effect && actual.error == fault_code &&
            actual.outcome == TraceOutcome::injected_failure &&
            actual.delegate_completed == (effect != FaultEffect::before));
    std::size_t present = 0;
    if (actual.op == FileOp::size) {
        if (effect == FaultEffect::after_full) REQUIRE(actual.size_result == prefix_size);
        else REQUIRE(!actual.size_result);
    } else if (actual.op == FileOp::write) {
        present = effect == FaultEffect::before ? 0 :
            effect == FaultEffect::after_prefix ? prefix : pending_bytes(reject).size();
        REQUIRE(actual.transferred == present);
    } else {
        REQUIRE(actual.op == FileOp::sync);
        present = pending_bytes(reject).size();
    }
    no_extra_calls(run);
    close_only(run, dir);
    // Native reopen in the process/page-cache model. Fully written but
    // unacknowledged bytes may survive; no claim about arbitrary power loss.
    native_reopen(dir, reject, present);
}

void test_failures(bool reject) {
    TestRoot root;
    const auto baseline = successful_baseline(root, reject);
    for (std::size_t call : {0U, 1U, 2U, 3U}) {
        for (auto effect : {FaultEffect::before, FaultEffect::after_full})
            fault_case(root, reject, baseline, call, effect);
    }
    const auto n = pending_bytes(reject).size();
    // Incomplete magic/header, exact header boundary, payload and trailer.
    for (auto prefix : {std::size_t{1}, wal_header_size - 1, wal_header_size,
                        wal_header_size + 1, n - wal_trailer_size, n - 1})
        fault_case(root, reject, baseline, 2, FaultEffect::after_prefix, prefix);
}

void test_no_io() {
    TestRoot root;
    for (int mode = 0; mode < 4; ++mode) {
        SerialLimits limits{};
        if (mode == 1) limits.domain_limits.max_mutations = 3;
        if (mode == 3) limits.domain_limits.max_accounts = 2;
        if (mode == 2) limits.journal_limits.max_wal_bytes = prefix_size + pending_bytes(false).size() - 1;
        const auto dir = make_fixture(root, limits);
        auto run = reopen_faulted(dir, {}, limits);
        const auto n = run.script->trace().size();
        decision(run.ledger->submit(create), d::Status::applied, 1, true);
        decision(run.ledger->submit(old_reject), d::Status::insufficient_funds, 2, true);
        decision(run.ledger->submit({id(1), d::CreateAccount{8}}), d::Status::id_conflict, 1);
        decision(run.ledger->submit({{}, d::CreateAccount{9}}), d::Status::invalid_request, std::nullopt);
        decision(run.ledger->submit({id(6), d::Transfer{7, 0, 0}}), d::Status::invalid_request, std::nullopt);
        if (mode == 1 || mode == 2) decision(run.ledger->submit(applied), d::Status::capacity, std::nullopt);
        if (mode == 3) decision(run.ledger->submit({id(8), d::CreateAccount{8}}), d::Status::capacity, std::nullopt);
        balances(*run.ledger, 3, 900, 100);
        REQUIRE(!run.ledger->get_outcome(id(4)).receipt);
        REQUIRE(run.ledger->state() == SerialState::ready &&
                run.script->trace().size() == n && run.script->script_complete());
        close_only(run, dir);
        REQUIRE(read_native(dir) == expected_prefix());
        auto reopened = SerialLedger::open_existing(dir, limits);
        balances(*reopened.ledger, 3, 900, 100);
        reopened.ledger->close();
    }
}
} // namespace

int main(int argc, char** argv) {
    try {
        REQUIRE(argc == 2);
        const std::string_view selected(argv[1]);
        if (selected == "applied") test_failures(false);
        else if (selected == "rejected") test_failures(true);
        else if (selected == "no_io") test_no_io();
        else throw std::runtime_error("unknown serial fault gate case");
        std::cout << selected << ": passed (native deterministic fail-stop; not power-loss proof)\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "serial fault gate failed: " << error.what() << '\n';
        return 1;
    }
}
