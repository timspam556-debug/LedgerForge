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
#include <thread>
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
                ("ledgerforge-concurrent-" + std::to_string(token) + "-" + std::to_string(i));
            if (fs::create_directory(dir)) { root_ = std::move(dir); return; }
        }
        throw std::runtime_error("cannot create isolated concurrent test root");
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
    x[1] = static_cast<std::byte>((n >> 8U) & 0xffU);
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
const auto io_error = std::make_error_code(std::errc::no_space_on_device);

void decision(const d::Decision& got, d::Status status, d::CommitSeq seq, bool replay = false) {
    REQUIRE(got == (d::Decision{status, seq, replay, false}));
}
void receipt(const SerialLedger& serial, const d::Mutation& m, d::Status status,
             d::CommitSeq seq) {
    REQUIRE(serial.get_outcome(m.request_id).receipt == (d::Receipt{m, status, seq}));
}
bool lock_busy(const fs::path& dir) {
    try { (void)LedgerLock::acquire(dir); } catch (const LedgerLockBusy&) { return true; }
    return false;
}
fs::path fixture(TestRoot& root, SerialLimits limits = {}) {
    auto dir = root.next();
    auto init = SerialLedger::initialize(dir, 1000, limits);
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
Instrumented adopt(const fs::path& dir, std::span<const FaultStep> script = {},
                   SerialLimits limits = {}) {
    auto plan = std::make_shared<FaultScriptState>(script);
    auto lock = LedgerLock::acquire(dir);
    auto native = std::make_unique<NativeFileOps>(DurableFile::open_existing(dir / "ledger.wal"));
    auto wrapper = std::make_unique<FaultFileOps>(std::move(native), plan);
    auto journal = JournalTestAccess::make(std::move(lock), std::move(wrapper),
                                           limits.journal_limits, dir);
    auto serial = SerialLedgerTestAccess::make(std::move(journal), limits.domain_limits);
    REQUIRE(serial->state() == SerialState::ready && lock_busy(dir));
    REQUIRE(serial->get_status() == (d::LedgerInfo{1000, 2, 2, 2}));
    receipt(*serial, account, d::Status::applied, 1);
    receipt(*serial, fund, d::Status::applied, 2);
    REQUIRE(!plan->trace().empty() && plan->trace().back().op == FileOp::sync);
    return {plan, std::move(serial), plan->trace().size()};
}
std::size_t baseline(TestRoot& root) {
    auto dir = fixture(root);
    auto run = adopt(dir);
    const auto n = run.baseline;
    run.serial->close();
    REQUIRE(!lock_busy(dir));
    return n;
}
FaultStep pause(std::size_t ordinal, std::shared_ptr<SyncBarrier> barrier) {
    return {ordinal, FileOp::sync, FaultEffect::pause_before_sync, 0, {}, std::move(barrier)};
}
FaultStep fail(std::size_t ordinal, FileOp operation, FaultEffect effect) {
    return {ordinal, operation, effect, 0, io_error, {}};
}
ConcurrentLimits options(std::size_t group = 1, std::size_t queued = 4,
                         std::size_t outstanding = 5, std::chrono::milliseconds wait = 0ms) {
    return {{queued, group, outstanding}, group, wait};
}
std::future<Completion> admit(ConcurrentLedger& runtime, const d::Mutation& m) {
    auto a = runtime.try_submit(m);
    REQUIRE(a.status == d::Status::ok && a.result.valid());
    return std::move(a.result);
}
void ready(std::future<Completion>& f, CompletionKind kind) {
    REQUIRE(f.wait_for(5s) == std::future_status::ready);
    auto got = f.get();
    REQUIRE(got.kind == kind && !got.decision);
}
void response(std::future<Completion>& f, d::Status status, d::CommitSeq seq,
              bool replayed = false) {
    REQUIRE(f.wait_for(5s) == std::future_status::ready);
    auto got = f.get();
    REQUIRE(got.kind == CompletionKind::response && got.decision);
    decision(*got.decision, status, seq, replayed);
}
void denied(ConcurrentLedger& runtime, d::Status status, const d::Mutation& m = pending) {
    auto a = runtime.try_submit(m);
    REQUIRE(a.status == status && !a.result.valid());
}
void good_report(const ShutdownReport& report, std::size_t cancelled = 0) {
    REQUIRE(!report.poisoned && !report.worker_error && !report.close_error &&
            report.cancelled_pending == cancelled);
}
void exact_error(const std::exception_ptr& error) {
    REQUIRE(error != nullptr);
    try { std::rethrow_exception(error); } catch (const std::system_error& e) {
        REQUIRE(e.code() == io_error);
        return;
    }
    throw std::runtime_error("expected original native fault error");
}
void check_trace_group(std::span<const FaultTraceEvent> calls, std::size_t n,
                       std::uint64_t offset, std::size_t bytes, bool paused = false,
                       bool failed_sync = false) {
    REQUIRE(calls.size() == 4 && calls[0].op == FileOp::size && calls[1].op == FileOp::size &&
            calls[2].op == FileOp::write && calls[3].op == FileOp::sync);
    REQUIRE(calls[0].size_result == offset && calls[1].size_result == offset &&
            calls[2].offset == offset && calls[2].count == bytes && calls[2].transferred == bytes);
    for (std::size_t i = 0; i < calls.size(); ++i) {
        REQUIRE(calls[i].ordinal == n + i + 1);
        if (i == 3 && failed_sync) {
            REQUIRE(calls[i].outcome == TraceOutcome::injected_failure &&
                    calls[i].scripted_effect == FaultEffect::before &&
                    !calls[i].delegate_completed && calls[i].error == io_error);
        } else {
            REQUIRE(calls[i].outcome == TraceOutcome::forwarded &&
                    calls[i].delegate_completed && !calls[i].error);
            if (i == 3 && paused)
                REQUIRE(calls[i].scripted_effect == FaultEffect::pause_before_sync);
            else REQUIRE(!calls[i].scripted_effect);
        }
    }
}
void close_trace(const Instrumented& run, std::size_t calls) {
    const auto trace = run.plan->trace();
    REQUIRE(trace.size() == run.baseline + calls + 1 && run.plan->script_complete() &&
            trace.back().op == FileOp::close && trace.back().ordinal == trace.size() &&
            trace.back().outcome == TraceOutcome::forwarded && trace.back().delegate_completed);
}
void reopen_first(const fs::path& dir) {
    REQUIRE(!lock_busy(dir));
    auto opened = SerialLedger::open_existing(dir);
    REQUIRE(opened.ledger->get_status() == (d::LedgerInfo{1000, 3, 3, 3}));
    receipt(*opened.ledger, account, d::Status::applied, 1);
    receipt(*opened.ledger, fund, d::Status::applied, 2);
    receipt(*opened.ledger, first, d::Status::applied, 3);
    REQUIRE(opened.ledger->get_account(7).balance == 100 &&
            opened.ledger->get_account(0).balance == 900 &&
            !opened.ledger->get_outcome(second.request_id).receipt &&
            !opened.ledger->get_outcome(rejected.request_id).receipt &&
            !opened.ledger->get_outcome(pending.request_id).receipt);
    opened.ledger->close();
    REQUIRE(fs::file_size(dir / "ledger.wal") == prior_bytes + 60);
}

void test_cancel() {
    TestRoot root;
    const auto n = baseline(root);
    const auto dir = fixture(root);
    auto barrier = std::make_shared<SyncBarrier>(10s);
    const std::array script{pause(n + 4, barrier)};
    auto run = adopt(dir, script);
    auto worker = ConcurrentLedger::start(std::move(run.serial), options(1, 2, 3));
    auto active = admit(*worker, first);
    REQUIRE(barrier->wait_until_arrived(5s));
    REQUIRE(active.wait_for(0ms) != std::future_status::ready && lock_busy(dir));
    { auto dropped = admit(*worker, second); } // capacity retained until writer resolves
    auto queued = admit(*worker, rejected);
    REQUIRE(worker->queue_stats() == (QueueStats{2, 1, 3, true}));
    denied(*worker, d::Status::busy);
    worker->request_stop(StopMode::cancel_pending);
    REQUIRE(worker->state() == RuntimeState::draining);
    ready(queued, CompletionKind::cancelled_no_effect);
    REQUIRE(active.wait_for(0ms) != std::future_status::ready);
    REQUIRE(worker->queue_stats() == (QueueStats{0, 1, 1, false}));
    denied(*worker, d::Status::unavailable);
    barrier->release();
    response(active, d::Status::applied, 3);
    auto report = worker->shutdown();
    good_report(report, 2);
    REQUIRE(worker->state() == RuntimeState::closed &&
            worker->queue_stats() == (QueueStats{0, 0, 0, false}));
    auto again = worker->shutdown(StopMode::cancel_pending, 0ms);
    good_report(again, 2);
    close_trace(run, 4);
    check_trace_group(run.plan->trace().subspan(n, 4), n, prior_bytes, 60, true);
    reopen_first(dir);
}
void test_drain() {
    TestRoot root;
    const auto n = baseline(root);
    const auto dir = fixture(root);
    auto barrier = std::make_shared<SyncBarrier>(10s);
    const std::array script{pause(n + 4, barrier)};
    auto run = adopt(dir, script);
    auto worker = ConcurrentLedger::start(std::move(run.serial), options(3, 3, 4));
    auto active = admit(*worker, first);
    REQUIRE(barrier->wait_until_arrived(5s));
    auto a = admit(*worker, second);
    auto b = admit(*worker, rejected);
    auto c = admit(*worker, second); // duplicate counts as a job, not a record
    REQUIRE(worker->queue_stats() == (QueueStats{3, 1, 4, true}));
    denied(*worker, d::Status::busy);
    worker->request_stop();
    denied(*worker, d::Status::unavailable);
    REQUIRE(active.wait_for(0ms) != std::future_status::ready &&
            a.wait_for(0ms) != std::future_status::ready &&
            b.wait_for(0ms) != std::future_status::ready &&
            c.wait_for(0ms) != std::future_status::ready);
    barrier->release();
    response(active, d::Status::applied, 3);
    response(a, d::Status::applied, 4);
    response(b, d::Status::insufficient_funds, 5);
    response(c, d::Status::applied, 4, true);
    good_report(worker->shutdown());
    close_trace(run, 8);
    check_trace_group(run.plan->trace().subspan(n, 4), n, prior_bytes, 60, true);
    check_trace_group(run.plan->trace().subspan(n + 4, 4), n + 4, prior_bytes + 60, 152);
    auto reopened = SerialLedger::open_existing(dir);
    REQUIRE(reopened.ledger->get_status() == (d::LedgerInfo{1000, 5, 3, 5}));
    receipt(*reopened.ledger, second, d::Status::applied, 4);
    receipt(*reopened.ledger, rejected, d::Status::insufficient_funds, 5);
    REQUIRE(reopened.ledger->get_account(7).balance == 95 && reopened.ledger->get_account(0).balance == 905);
    reopened.ledger->close();
}
void test_failure() {
    TestRoot root;
    const auto n = baseline(root);
    const auto dir = fixture(root);
    auto barrier = std::make_shared<SyncBarrier>(10s);
    const std::array script{pause(n + 4, barrier), fail(n + 8, FileOp::sync, FaultEffect::before)};
    auto run = adopt(dir, script);
    auto worker = ConcurrentLedger::start(std::move(run.serial), options(3, 4, 5));
    auto active = admit(*worker, first);
    REQUIRE(barrier->wait_until_arrived(5s));
    auto a = admit(*worker, second);
    auto b = admit(*worker, rejected);
    auto c = admit(*worker, second);
    auto d = admit(*worker, pending);
    denied(*worker, d::Status::busy, create(9, 10));
    REQUIRE(a.wait_for(0ms) != std::future_status::ready &&
            active.wait_for(0ms) != std::future_status::ready);
    barrier->release();
    response(active, d::Status::applied, 3);
    ready(a, CompletionKind::abandoned_unknown);
    ready(b, CompletionKind::abandoned_unknown);
    ready(c, CompletionKind::abandoned_unknown);
    ready(d, CompletionKind::cancelled_no_effect);
    REQUIRE(worker->state() == RuntimeState::poisoned);
    denied(*worker, d::Status::unavailable);
    worker->request_stop();
    REQUIRE(worker->state() == RuntimeState::poisoned); // stop CAS cannot overwrite
    const auto report = worker->shutdown();
    REQUIRE(report.poisoned && report.cancelled_pending == 1 && !report.close_error);
    exact_error(report.worker_error);
    const auto repeated = worker->shutdown();
    REQUIRE(repeated.poisoned && repeated.worker_error == report.worker_error &&
            repeated.cancelled_pending == 1);
    close_trace(run, 8);
    check_trace_group(run.plan->trace().subspan(n, 4), n, prior_bytes, 60, true);
    check_trace_group(run.plan->trace().subspan(n + 4, 4), n + 4, prior_bytes + 60, 152, false, true);
    // Complete unacknowledged bytes are present: native recovery may replay
    // them. This is a process/page-cache model, not an arbitrary power cut.
    auto native = SerialLedger::open_existing(dir);
    REQUIRE(native.ledger->get_status() == (d::LedgerInfo{1000, 5, 3, 5}));
    receipt(*native.ledger, first, d::Status::applied, 3);
    receipt(*native.ledger, second, d::Status::applied, 4);
    receipt(*native.ledger, rejected, d::Status::insufficient_funds, 5);
    REQUIRE(!native.ledger->get_outcome(pending.request_id).receipt);
    REQUIRE(native.ledger->get_account(7).balance == 95 && native.ledger->get_account(0).balance == 905);
    decision(native.ledger->submit(second), d::Status::applied, 4, true);
    decision(native.ledger->submit(rejected), d::Status::insufficient_funds, 5, true);
    decision(native.ledger->submit(pending), d::Status::applied, 6);
    native.ledger->close();
}
void test_grace() {
    TestRoot root;
    const auto n = baseline(root);
    const auto dir = fixture(root);
    auto barrier = std::make_shared<SyncBarrier>(10s);
    const std::array script{pause(n + 4, barrier)};
    auto run = adopt(dir, script);
    auto worker = ConcurrentLedger::start(std::move(run.serial), options());
    auto active = admit(*worker, first);
    REQUIRE(barrier->wait_until_arrived(5s));
    auto queued = admit(*worker, second);
    auto shutdown = std::async(std::launch::async, [&] {
        return worker->shutdown(StopMode::drain, 0ms);
    });
    // Queued cancellation positively proves grace escalation, while join is
    // still waiting on actual native sync. No sleeps or time-based scheduling.
    ready(queued, CompletionKind::cancelled_no_effect);
    REQUIRE(shutdown.wait_for(0ms) != std::future_status::ready &&
            active.wait_for(0ms) != std::future_status::ready && lock_busy(dir));
    barrier->release();
    response(active, d::Status::applied, 3);
    REQUIRE(shutdown.wait_for(5s) == std::future_status::ready);
    auto report = shutdown.get();
    good_report(report, 1);
    REQUIRE(report.grace_expired);
    close_trace(run, 4);
    reopen_first(dir);
}
template<class E> void throws(auto&& action) {
    try { action(); } catch (const E&) { return; }
    throw std::runtime_error("expected invalid runtime configuration");
}
void test_lifecycle() {
    TestRoot root;
    throws<std::invalid_argument>([] { (void)ConcurrentLedger::start({}); });
    for (int i = 0; i < 7; ++i) {
        SerialLimits serial_limits{};
        if (i == 0) serial_limits.journal_limits.max_group_records = 1;
        const auto dir = fixture(root, serial_limits);
        auto native = SerialLedger::open_existing(dir, serial_limits);
        auto limits = options(2);
        if (i == 1) limits.max_group_jobs = 0;
        if (i == 2) limits.max_group_jobs = 65;
        if (i == 3) limits.queue.max_in_flight = 1;
        if (i == 4) limits.max_group_wait = 101ms;
        if (i == 5) limits.queue.max_queued = 0;
        if (i == 6) native.ledger->close();
        throws<std::invalid_argument>([&] { (void)ConcurrentLedger::start(std::move(native.ledger), limits); });
        REQUIRE(!lock_busy(dir));
    }
    {
        const auto dir = fixture(root);
        auto run = adopt(dir);
        auto worker = ConcurrentLedger::start(std::move(run.serial), options(3, 4, 5, 100ms));
        throws<std::invalid_argument>([&] { (void)worker->shutdown(StopMode::drain, -1ms); });
        denied(*worker, d::Status::invalid_request, create(0, 8));
        // Stop may race first dequeue/collection: both FIFO drain paths must
        // wake promptly rather than wait indefinitely holding a lease.
        auto admitted = admit(*worker, first);
        worker->request_stop();
        response(admitted, d::Status::applied, 3);
        good_report(worker->shutdown());
        close_trace(run, 4);
        reopen_first(dir);
    }
    {
        const auto dir = fixture(root);
        auto run = adopt(dir);
        {
            auto worker = ConcurrentLedger::start(std::move(run.serial), options());
            REQUIRE(worker->state() == RuntimeState::running && lock_busy(dir));
        } // idle destructor must wake/join and close
        close_trace(run, 0);
        REQUIRE(!lock_busy(dir));
    }
    for (auto effect : {FaultEffect::before, FaultEffect::after_full}) {
        const auto n = baseline(root);
        const auto dir = fixture(root);
        const std::array script{fail(n + 1, FileOp::close, effect)};
        auto run = adopt(dir, script);
        auto worker = ConcurrentLedger::start(std::move(run.serial), options());
        auto report = worker->shutdown();
        REQUIRE(!report.poisoned && !report.worker_error && report.cancelled_pending == 0);
        exact_error(report.close_error);
        REQUIRE(worker->state() == RuntimeState::closed && !lock_busy(dir));
        REQUIRE(worker->shutdown().close_error == report.close_error);
        const auto trace = run.plan->trace();
        REQUIRE(run.plan->script_complete() && trace.size() == n + 1 &&
                trace.back().op == FileOp::close && trace.back().outcome == TraceOutcome::injected_failure &&
                trace.back().scripted_effect == effect &&
                trace.back().delegate_completed == (effect == FaultEffect::after_full));
        REQUIRE(fs::file_size(dir / "ledger.wal") == prior_bytes);
    }
}

void test_producers() {
    TestRoot root;
    auto dir = fixture(root);
    auto run = adopt(dir);
    auto worker = ConcurrentLedger::start(std::move(run.serial), options(8, 128, 128, 2ms));
    constexpr std::size_t producers = 4, each = 24;
    std::array<std::array<std::future<Completion>, each>, producers> futures;
    std::array<std::exception_ptr, producers> errors{};
    std::array<std::jthread, producers> threads;
    for (std::size_t p = 0; p < producers; ++p) {
        threads[p] = std::jthread([&, p] {
            try {
                for (std::size_t i = 0; i < each; ++i) {
                    const auto id = static_cast<unsigned>(20 + p * each + i);
                    futures[p][i] = admit(*worker, create(id, id));
                }
            } catch (...) { errors[p] = std::current_exception(); }
        });
    }
    for (auto& t : threads) t.join();
    for (auto& error : errors) if (error) std::rethrow_exception(error);
    worker->request_stop();
    std::array<bool, producers * each> seen{};
    for (auto& one : futures) {
        d::CommitSeq previous = 2;
        for (auto& f : one) {
            REQUIRE(f.wait_for(5s) == std::future_status::ready);
            const auto response = f.get();
            REQUIRE(response.kind == CompletionKind::response && response.decision &&
                    response.decision->status == d::Status::applied && response.decision->sequence &&
                    !response.decision->replayed && !response.decision->needs_record);
            const auto seq = *response.decision->sequence;
            REQUIRE(seq > previous && seq >= 3 && seq < 3 + seen.size() && !seen[seq - 3]);
            seen[seq - 3] = true;
            previous = seq; // FIFO within each producer
        }
    }
    good_report(worker->shutdown());
    REQUIRE(worker->queue_stats() == (QueueStats{0, 0, 0, false}));
    const auto trace = run.plan->trace().subspan(run.baseline);
    REQUIRE(!trace.empty() && (trace.size() - 1) % 4 == 0 &&
            trace.back().op == FileOp::close && run.plan->script_complete());
    std::size_t bytes = 0;
    for (std::size_t i = 0; i + 1 < trace.size(); i += 4) {
        REQUIRE(trace[i + 2].count && *trace[i + 2].count >= 60 && *trace[i + 2].count <= 8 * 60);
        check_trace_group(trace.subspan(i, 4), run.baseline + i, prior_bytes + bytes,
                          *trace[i + 2].count);
        bytes += *trace[i + 2].count;
    }
    REQUIRE(bytes == producers * each * 60);
    auto native = SerialLedger::open_existing(dir);
    REQUIRE(native.ledger->get_status() == (d::LedgerInfo{1000, 2 + producers * each,
            2 + producers * each, 2 + producers * each}));
    for (unsigned id = 20; id < 20 + producers * each; ++id) {
        const auto got = native.ledger->get_outcome(rid(id));
        REQUIRE(got.receipt && got.receipt->mutation == create(id, id));
    }
    native.ledger->close();
}
} // namespace

int main(int argc, char** argv) {
    try {
        REQUIRE(argc == 2);
        const std::string_view test(argv[1]);
        if (test == "cancel") test_cancel();
        else if (test == "drain") test_drain();
        else if (test == "failure") test_failure();
        else if (test == "grace") test_grace();
        else if (test == "lifecycle") test_lifecycle();
        else if (test == "producers") test_producers();
        else throw std::runtime_error("unknown concurrent test");
        std::cout << test << ": passed (native runtime; not power-loss proof)\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "concurrent test failed: " << e.what() << '\n';
        return 1;
    }
}
