#include "ledgerforge/engine/concurrent_ledger.hpp"
#include "ledgerforge/storage/recovery.hpp"
#include "fault_file_ops.hpp"

#include <array>
#include <chrono>
#include <filesystem>
#include <future>
#include <iostream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

namespace ledgerforge::storage {
struct JournalTestAccess {
    static std::unique_ptr<Journal> make(LedgerLock&& lock, std::unique_ptr<FileOps> file,
        const std::filesystem::path& directory) {
        return std::unique_ptr<Journal>(new Journal(
            std::move(lock), std::move(file), JournalLimits{}, directory));
    }
};
}
namespace ledgerforge::engine {
struct SerialLedgerTestAccess {
    static std::unique_ptr<SerialLedger> make(std::unique_ptr<storage::Journal> journal) {
        auto recovered = storage::RecoveryScanner::recover(*journal);
        auto result = std::unique_ptr<SerialLedger>(new SerialLedger);
        result->adopt_ready(std::move(journal), std::move(recovered.ledger));
        return result;
    }
};
}

using namespace ledgerforge::engine;
using namespace ledgerforge::storage;
using namespace ledgerforge::test_support;
using namespace std::chrono_literals;
namespace d = ledgerforge::domain;
namespace fs = std::filesystem;
namespace {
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
                ("ledgerforge-concurrent-reads-" + std::to_string(token) + "-" + std::to_string(i));
            if (fs::create_directory(dir)) { root_ = std::move(dir); return; }
        }
        throw std::runtime_error("cannot create isolated read test root");
    }
    ~TestRoot() noexcept { std::error_code ec; fs::remove_all(root_, ec); }
    TestRoot(const TestRoot&) = delete;
    TestRoot& operator=(const TestRoot&) = delete;
    fs::path next() { return root_ / std::to_string(next_++); }
private:
    fs::path root_;
    unsigned next_ = 0;
};

d::RequestId rid(unsigned n) {
    d::RequestId x{};
    x[0] = static_cast<std::byte>(n & 0xffU);
    return x;
}
d::Mutation create(unsigned n, d::AccountId account) { return {rid(n), d::CreateAccount{account}}; }
d::Mutation transfer(unsigned n, d::AccountId from, d::AccountId to, d::Amount amount) {
    return {rid(n), d::Transfer{from, to, amount}};
}
const auto account = create(1, 7);
const auto fund = transfer(2, 0, 7, 100);
const auto first = create(3, 8);
const auto second = transfer(4, 7, 0, 5);
const auto rejected = transfer(5, 7, 0, 200);
const auto pending = create(6, 9);
constexpr std::uint64_t prior_bytes = 40 + 60 + 76;
const auto native_error = std::make_error_code(std::errc::no_space_on_device);

void decision(const d::Decision& got, d::Status status, d::CommitSeq seq,
              bool replayed = false) {
    REQUIRE(got == (d::Decision{status, seq, replayed, false}));
}
bool lock_busy(const fs::path& dir) {
    try { (void)LedgerLock::acquire(dir); } catch (const LedgerLockBusy&) { return true; }
    return false;
}
fs::path fixture(TestRoot& root) {
    auto dir = root.next();
    auto init = SerialLedger::initialize(dir, 1000);
    decision(init.ledger->submit(account), d::Status::applied, 1);
    decision(init.ledger->submit(fund), d::Status::applied, 2);
    init.ledger->close();
    dir = fs::canonical(dir);
    REQUIRE(fs::file_size(dir / "ledger.wal") == prior_bytes);
    return dir;
}
struct Instrumented {
    std::shared_ptr<FaultScriptState> plan;
    std::unique_ptr<SerialLedger> serial;
    std::size_t baseline{};
};
Instrumented adopt(const fs::path& dir, std::span<const FaultStep> script = {}) {
    auto plan = std::make_shared<FaultScriptState>(script);
    auto lock = LedgerLock::acquire(dir);
    auto native = std::make_unique<NativeFileOps>(DurableFile::open_existing(dir / "ledger.wal"));
    auto wrapper = std::make_unique<FaultFileOps>(std::move(native), plan);
    auto journal = JournalTestAccess::make(std::move(lock), std::move(wrapper), dir);
    auto serial = SerialLedgerTestAccess::make(std::move(journal));
    REQUIRE(serial->get_status() == (d::LedgerInfo{1000, 2, 2, 2}));
    REQUIRE(!plan->trace().empty() && plan->trace().back().op == FileOp::sync);
    return {plan, std::move(serial), plan->trace().size()};
}
std::size_t baseline(TestRoot& root) {
    auto dir = fixture(root);
    auto run = adopt(dir);
    const auto n = run.baseline;
    run.serial->close();
    return n;
}
FaultStep pause(std::size_t ordinal, std::shared_ptr<SyncBarrier> barrier) {
    return {ordinal, FileOp::sync, FaultEffect::pause_before_sync, 0, {}, std::move(barrier)};
}
ConcurrentLimits options(std::size_t group = 3) {
    return {{4, group, 5}, group, 0ms};
}
std::future<Completion> admit(ConcurrentLedger& worker, const d::Mutation& m) {
    auto got = worker.try_submit(m);
    REQUIRE(got.status == d::Status::ok && got.result.valid());
    return std::move(got.result);
}
void ready(std::future<Completion>& f, CompletionKind kind) {
    REQUIRE(f.wait_for(5s) == std::future_status::ready);
    auto got = f.get();
    REQUIRE(got.kind == kind && !got.decision);
}
void response(std::future<Completion>& f, d::Status status, d::CommitSeq seq, bool replay = false) {
    REQUIRE(f.wait_for(5s) == std::future_status::ready);
    auto got = f.get();
    REQUIRE(got.kind == CompletionKind::response && got.decision);
    decision(*got.decision, status, seq, replay);
}
template<class E> void throws(auto&& action) {
    try { action(); } catch (const E&) { return; }
    throw std::runtime_error("expected rejected concurrent read");
}
void exception_code(const std::exception_ptr& error, std::error_code expected) {
    REQUIRE(error != nullptr);
    try { std::rethrow_exception(error); } catch (const std::system_error& e) {
        REQUIRE(e.code() == expected);
        return;
    }
    throw std::runtime_error("expected exact worker diagnostic");
}
void healthy(const ShutdownReport& report, std::size_t cancels = 0) {
    REQUIRE(!report.poisoned && !report.worker_error && !report.close_error &&
            report.cancelled_pending == cancels);
}
void receipt(const OutcomeRead& outcome, const d::Mutation& m, d::Status status,
             d::CommitSeq seq, d::CommitSeq observed) {
    REQUIRE(outcome.request_id == m.request_id && outcome.observed_seq == observed &&
            outcome.receipt == (d::Receipt{m, status, seq}));
}
void close_trace(const Instrumented& run, std::size_t calls) {
    const auto trace = run.plan->trace();
    REQUIRE(trace.size() == run.baseline + calls + 1 && run.plan->script_complete() &&
            trace.back().op == FileOp::close && trace.back().ordinal == trace.size() &&
            trace.back().outcome == TraceOutcome::forwarded && trace.back().delegate_completed);
}
void check_reopen(const fs::path& dir, bool group_present) {
    REQUIRE(!lock_busy(dir));
    auto opened = SerialLedger::open_existing(dir);
    auto& serial = *opened.ledger;
    const auto seq = group_present ? 5U : 3U;
    REQUIRE(serial.get_status() == (d::LedgerInfo{1000, seq, 3, seq}));
    receipt(serial.get_outcome(account.request_id), account, d::Status::applied, 1, seq);
    receipt(serial.get_outcome(fund.request_id), fund, d::Status::applied, 2, seq);
    receipt(serial.get_outcome(first.request_id), first, d::Status::applied, 3, seq);
    REQUIRE(serial.get_account(7).balance == (group_present ? 95 : 100));
    REQUIRE(serial.get_account(0).balance == (group_present ? 905 : 900));
    REQUIRE(!serial.get_outcome(pending.request_id).receipt);
    if (group_present) {
        receipt(serial.get_outcome(second.request_id), second, d::Status::applied, 4, seq);
        receipt(serial.get_outcome(rejected.request_id), rejected, d::Status::insufficient_funds, 5, seq);
        decision(serial.submit(second), d::Status::applied, 4, true);
        decision(serial.submit(rejected), d::Status::insufficient_funds, 5, true);
    } else {
        REQUIRE(!serial.get_outcome(second.request_id).receipt &&
                !serial.get_outcome(rejected.request_id).receipt);
    }
    serial.close();
    REQUIRE(fs::file_size(dir / "ledger.wal") == prior_bytes + 60 + (group_present ? 152 : 0));
}

template<class T> struct AsyncCall {
    std::future<void> entered;
    std::future<T> result;
};
template<class F> auto start_call(F action) {
    using T = decltype(action());
    std::promise<void> entered;
    auto signal = entered.get_future();
    auto result = std::async(std::launch::async,
        [action = std::move(action), entry = std::move(entered)]() mutable {
            entry.set_value();
            return action();
        });
    return AsyncCall<T>{std::move(signal), std::move(result)};
}
template<class T> void blocked(AsyncCall<T>& call) {
    // Entry signal confirms the reader has started. A bounded future wait
    // tests non-completion while the *actual* native sync barrier is held;
    // no sleep-based scheduling or claim of real-time latency.
    REQUIRE(call.entered.wait_for(5s) == std::future_status::ready);
    call.entered.get();
    REQUIRE(call.result.wait_for(50ms) == std::future_status::timeout);
}
template<class T> T finish(AsyncCall<T>& call) {
    REQUIRE(call.result.wait_for(5s) == std::future_status::ready);
    return call.result.get();
}
struct ReleaseOnExit {
    std::shared_ptr<SyncBarrier> barrier;
    ~ReleaseOnExit() { barrier->release(); }
};

void test_visibility(bool fail_sync) {
    TestRoot root;
    const auto n = baseline(root);
    const auto dir = fixture(root);
    auto before_first = std::make_shared<SyncBarrier>(10s);
    auto before_group = std::make_shared<SyncBarrier>(10s);
    const std::array script{pause(n + 4, before_first), pause(n + 8, before_group)};
    auto run = adopt(dir, script);
    auto worker = ConcurrentLedger::start(std::move(run.serial), options());

    REQUIRE(worker->get_status() == (d::LedgerInfo{1000, 2, 2, 2}));
    const auto absent = worker->get_account(999);
    REQUIRE(absent.account_id == 999 && !absent.balance && absent.observed_seq == 2);
    const auto unknown = worker->get_outcome(rid(90));
    REQUIRE(unknown.request_id == rid(90) && !unknown.receipt && unknown.observed_seq == 2);
    throws<std::invalid_argument>([&] { (void)worker->get_account(d::max_value + 1); });
    throws<std::invalid_argument>([&] { (void)worker->get_outcome({}); });
    REQUIRE(worker->state() == RuntimeState::running);

    auto active = admit(*worker, first);
    REQUIRE(before_first->wait_until_arrived(5s));
    auto a = admit(*worker, second);
    auto b = admit(*worker, rejected);
    auto dup = admit(*worker, second);
    std::optional<std::future<Completion>> queued;
    if (fail_sync) queued.emplace(admit(*worker, pending));
    before_first->release();
    response(active, d::Status::applied, 3);
    REQUIRE(before_group->wait_until_arrived(5s));
    REQUIRE(a.wait_for(0ms) != std::future_status::ready &&
            b.wait_for(0ms) != std::future_status::ready &&
            dup.wait_for(0ms) != std::future_status::ready);

    auto status = start_call([&] { return worker->get_status(); });
    auto balance = start_call([&] { return worker->get_account(7); });
    auto treasury = start_call([&] { return worker->get_account(0); });
    auto outcome_a = start_call([&] { return worker->get_outcome(second.request_id); });
    auto outcome_b = start_call([&] { return worker->get_outcome(rejected.request_id); });
    // If any assertion throws, release before waiting async destructors.
    ReleaseOnExit release{before_group};
    blocked(status);
    blocked(balance);
    blocked(treasury);
    blocked(outcome_a);
    blocked(outcome_b);
    if (fail_sync) {
        before_group->cancel(); // exact actual pause failure before sync
        throws<std::logic_error>([&] { (void)finish(status); });
        throws<std::logic_error>([&] { (void)finish(balance); });
        throws<std::logic_error>([&] { (void)finish(treasury); });
        throws<std::logic_error>([&] { (void)finish(outcome_a); });
        throws<std::logic_error>([&] { (void)finish(outcome_b); });
        ready(a, CompletionKind::abandoned_unknown);
        ready(b, CompletionKind::abandoned_unknown);
        ready(dup, CompletionKind::abandoned_unknown);
        ready(*queued, CompletionKind::cancelled_no_effect);
        REQUIRE(worker->state() == RuntimeState::poisoned);
        auto report = worker->shutdown();
        REQUIRE(report.poisoned && report.cancelled_pending == 1 && !report.close_error);
        exception_code(report.worker_error, std::make_error_code(std::errc::operation_canceled));
    } else {
        before_group->release();
        // Readers may linearize before or after response publication. All
        // must see the whole synchronized group; no further writes exist.
        REQUIRE(finish(status) == (d::LedgerInfo{1000, 5, 3, 5}));
        const auto user = finish(balance);
        const auto tr = finish(treasury);
        REQUIRE(user.account_id == 7 && user.balance == 95 && user.observed_seq == 5 &&
                tr.account_id == 0 && tr.balance == 905 && tr.observed_seq == 5);
        receipt(finish(outcome_a), second, d::Status::applied, 4, 5);
        receipt(finish(outcome_b), rejected, d::Status::insufficient_funds, 5, 5);
        response(a, d::Status::applied, 4);
        response(b, d::Status::insufficient_funds, 5);
        response(dup, d::Status::applied, 4, true);
        REQUIRE(worker->get_status() == (d::LedgerInfo{1000, 5, 3, 5}));
        receipt(worker->get_outcome(second.request_id), second, d::Status::applied, 4, 5);
        worker->request_stop();
        throws<std::logic_error>([&] { (void)worker->get_status(); });
        throws<std::logic_error>([&] { (void)worker->get_account(7); });
        throws<std::logic_error>([&] { (void)worker->get_outcome(second.request_id); });
        healthy(worker->shutdown());
    }
    REQUIRE(worker->state() == RuntimeState::closed);
    throws<std::logic_error>([&] { (void)worker->get_status(); });
    throws<std::logic_error>([&] { (void)worker->get_account(7); });
    throws<std::logic_error>([&] { (void)worker->get_outcome(second.request_id); });
    close_trace(run, 8);
    const auto trace = run.plan->trace();
    REQUIRE(trace[n + 2].op == FileOp::write && trace[n + 2].count == 60 &&
            trace[n + 3].op == FileOp::sync && trace[n + 3].delegate_completed &&
            trace[n + 6].op == FileOp::write && trace[n + 6].count == 152 &&
            trace[n + 7].op == FileOp::sync &&
            trace[n + 7].delegate_completed == !fail_sync);
    if (fail_sync) {
        REQUIRE(trace[n + 7].outcome == TraceOutcome::injected_failure &&
                trace[n + 7].error == std::errc::operation_canceled);
    } else REQUIRE(trace[n + 7].outcome == TraceOutcome::forwarded);
    // Fully written unacknowledged frames exist even when native sync was
    // cancelled. Native reopen tests the process/page-cache model, not power loss.
    check_reopen(dir, true);
}

void test_after_sync_failure() {
    TestRoot root;
    const auto n = baseline(root);
    auto dir = fixture(root);
    auto before_first = std::make_shared<SyncBarrier>(10s);
    const std::array script{pause(n + 4, before_first),
        FaultStep{n + 8, FileOp::sync, FaultEffect::after_full, 0, native_error, {}}};
    auto run = adopt(dir, script);
    auto worker = ConcurrentLedger::start(std::move(run.serial), options());
    auto active = admit(*worker, first);
    REQUIRE(before_first->wait_until_arrived(5s));
    auto a = admit(*worker, second);
    auto b = admit(*worker, rejected);
    auto dup = admit(*worker, second);
    before_first->release();
    response(active, d::Status::applied, 3);
    ready(a, CompletionKind::abandoned_unknown);
    ready(b, CompletionKind::abandoned_unknown);
    ready(dup, CompletionKind::abandoned_unknown);
    REQUIRE(worker->state() == RuntimeState::poisoned);
    throws<std::logic_error>([&] { (void)worker->get_status(); });
    throws<std::logic_error>([&] { (void)worker->get_account(7); });
    throws<std::logic_error>([&] { (void)worker->get_outcome(second.request_id); });
    const auto report = worker->shutdown();
    REQUIRE(report.poisoned && !report.close_error);
    exception_code(report.worker_error, native_error);
    close_trace(run, 8);
    const auto& fault = run.plan->trace()[n + 7];
    REQUIRE(fault.op == FileOp::sync && fault.delegate_completed &&
            fault.outcome == TraceOutcome::injected_failure && fault.error == native_error &&
            fault.scripted_effect == FaultEffect::after_full);
    check_reopen(dir, true);
}

void test_simultaneous_shutdown() {
    TestRoot root;
    const auto n = baseline(root);
    const auto dir = fixture(root);
    auto barrier = std::make_shared<SyncBarrier>(10s);
    const std::array script{pause(n + 4, barrier)};
    auto run = adopt(dir, script);
    auto worker = ConcurrentLedger::start(std::move(run.serial), options(1));
    auto active = admit(*worker, first);
    REQUIRE(barrier->wait_until_arrived(5s));
    auto queued = admit(*worker, pending);
    auto a = start_call([&] { return worker->shutdown(StopMode::drain, 0ms); });
    // First shutdown has definitely escalated to cancel while holding join.
    ready(queued, CompletionKind::cancelled_no_effect);
    auto b = start_call([&] { return worker->shutdown(StopMode::cancel_pending, 1s); });
    ReleaseOnExit release{barrier};
    blocked(a);
    blocked(b);
    REQUIRE(active.wait_for(0ms) != std::future_status::ready && lock_busy(dir));
    barrier->release();
    response(active, d::Status::applied, 3);
    const auto one = finish(a);
    const auto two = finish(b);
    healthy(one, 1);
    healthy(two, 1);
    REQUIRE(one.grace_expired && two.grace_expired &&
            one.worker_error == two.worker_error && one.close_error == two.close_error);
    REQUIRE(worker->state() == RuntimeState::closed);
    close_trace(run, 4); // exactly one close, no hidden extra sync
    check_reopen(dir, false);
}

void test_stop_admission_race() {
    TestRoot root;
    const auto n = baseline(root);
    for (unsigned iteration = 0; iteration < 16; ++iteration) {
        const auto dir = fixture(root);
        auto barrier = std::make_shared<SyncBarrier>(10s);
        const std::array script{pause(n + 4, barrier)};
        auto run = adopt(dir, script);
        auto worker = ConcurrentLedger::start(std::move(run.serial), options(1));
        auto active = admit(*worker, first);
        REQUIRE(barrier->wait_until_arrived(5s));
        std::promise<void> go;
        auto start = go.get_future().share();
        auto producer = start_call([&] {
            start.wait();
            return worker->try_submit(pending);
        });
        // If launching the second task throws, unblock the producer
        // before its async future destructor waits.
        struct OpenStartOnExit {
            std::promise<void>& signal;
            bool opened = false;
            ~OpenStartOnExit() { if (!opened) { try { signal.set_value(); } catch (...) {} } }
        } unblock{go};
        auto stopper = start_call([&] {
            start.wait();
            worker->request_stop(StopMode::cancel_pending);
            return true;
        });
        // Both tasks started before allowing them to race.
        const bool both_entered = producer.entered.wait_for(5s) == std::future_status::ready &&
                                  stopper.entered.wait_for(5s) == std::future_status::ready;
        go.set_value();
        unblock.opened = true;
        REQUIRE(both_entered);
        auto submitted = finish(producer);
        REQUIRE(finish(stopper));
        ReleaseOnExit release{barrier};
        const bool admitted = submitted.status == d::Status::ok;
        if (admitted) ready(submitted.result, CompletionKind::cancelled_no_effect);
        else REQUIRE(submitted.status == d::Status::unavailable && !submitted.result.valid());
        REQUIRE(worker->state() == RuntimeState::draining);
        REQUIRE(active.wait_for(0ms) != std::future_status::ready);
        barrier->release();
        response(active, d::Status::applied, 3);
        healthy(worker->shutdown(), admitted ? 1U : 0U);
        close_trace(run, 4);
        check_reopen(dir, false);
    }
}
} // namespace

int main(int argc, char** argv) {
    try {
        REQUIRE(argc == 2);
        const std::string_view test(argv[1]);
        if (test == "visibility") test_visibility(false);
        else if (test == "failed_sync") test_visibility(true);
        else if (test == "after_sync_failure") test_after_sync_failure();
        else if (test == "simultaneous_shutdown") test_simultaneous_shutdown();
        else if (test == "stop_admission") test_stop_admission_race();
        else throw std::runtime_error("unknown concurrent read test");
        std::cout << test << ": passed (native gated read; not power-loss proof)\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "concurrent read test failed: " << e.what() << '\n';
        return 1;
    }
}
