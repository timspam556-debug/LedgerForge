#include "ledgerforge/storage/recovery.hpp"
#include "fault_file_ops.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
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

// Defined only in this test executable. No production factory, public test
// flag, raw WAL escape, or private recovery completion call. RecoveryScanner
// is the sole path to READY.
struct JournalTestAccess {
    static std::unique_ptr<Journal> make(
        LedgerLock&& lock, std::unique_ptr<FileOps> file, const std::filesystem::path& directory,
        std::function<DirectorySyncResult(const std::filesystem::path&)> barrier) {
        return std::unique_ptr<Journal>(new Journal(
            std::move(lock), std::move(file), JournalLimits{}, directory, std::move(barrier)));
    }
};

} // namespace ledgerforge::storage

using namespace ledgerforge::storage;
using namespace ledgerforge::test_support;
namespace domain = ledgerforge::domain;
namespace fs = std::filesystem;

namespace {

using Bytes = std::vector<std::byte>;

const auto file_error = std::make_error_code(std::errc::no_space_on_device);
const auto namespace_error = std::make_error_code(std::errc::permission_denied);

void check(bool value, const char* expression, int line) {
    if (!value) {
        throw std::runtime_error(std::string("line ") + std::to_string(line) +
                                 ": " + expression);
    }
}
#define REQUIRE(expr) check(static_cast<bool>(expr), #expr, __LINE__)

template<class Action>
void expect_system(std::error_code expected, Action&& action) {
    try {
        std::forward<Action>(action)();
    } catch (const std::system_error& error) {
        REQUIRE(error.code() == expected);
        return;
    }
    throw std::runtime_error("expected exact programmed std::system_error");
}

template<class Action>
void expect_logic(Action&& action) {
    try {
        std::forward<Action>(action)();
    } catch (const FaultScriptError&) {
        throw; // A mismatched script is never a successful state-gate test.
    } catch (const std::logic_error&) {
        return;
    }
    throw std::runtime_error("expected journal state rejection");
}

class TestRoot {
public:
    TestRoot() {
        const auto suffix = std::chrono::steady_clock::now().time_since_epoch().count();
        for (int attempt = 0; attempt < 100; ++attempt) {
            auto path = fs::temp_directory_path() /
                        ("ledgerforge-recovery-faults-" + std::to_string(suffix) + "-" +
                         std::to_string(attempt));
            if (fs::create_directory(path)) {
                root_ = std::move(path);
                return;
            }
        }
        throw std::runtime_error("could not create isolated recovery fault test root");
    }
    ~TestRoot() noexcept {
        // Exclusive test-created directory only; never remove a user path.
        std::error_code ec;
        fs::remove_all(root_, ec);
    }
    TestRoot(const TestRoot&) = delete;
    TestRoot& operator=(const TestRoot&) = delete;
    [[nodiscard]] fs::path next_path() { return root_ / ("case-" + std::to_string(next_++)); }

private:
    fs::path root_;
    std::size_t next_ = 0;
};

WalRequestId id(unsigned number) {
    WalRequestId result{};
    result[0] = static_cast<std::byte>(number & 0xffU);
    result[1] = static_cast<std::byte>((number >> 8U) & 0xffU);
    return result;
}

Bytes encoded(const WalRecord& record) {
    const auto result = encode_wal_frame(record);
    REQUIRE(result.ok());
    return {result.frame.view().begin(), result.frame.view().end()};
}

void append_bytes(Bytes& target, const Bytes& suffix) {
    target.insert(target.end(), suffix.begin(), suffix.end());
}

const std::array durable_records{
    WalRecord{1, WalCreate{id(1), WalOutcome::applied, 7}},
    WalRecord{2, WalTransfer{id(2), WalOutcome::insufficient_funds, 7, 0, 10}},
    WalRecord{3, WalTransfer{id(3), WalOutcome::applied, 0, 7, 100}},
};

const WalRecord pending_record{4, WalTransfer{id(4), WalOutcome::applied, 7, 0, 5}};
constexpr std::size_t old_prefix_size = 252; // 40 genesis + 60 create + 76 + 76
constexpr std::size_t tail_size = 37;
const std::array<std::uint64_t, 4> complete_offsets{0, 40, 100, 176};

struct Fixture {
    fs::path directory;
    Bytes durable_prefix;
    Bytes original;
    bool torn;
};

Bytes read_native(const fs::path& directory) {
    auto lock = LedgerLock::acquire(directory);
    auto file = DurableFile::open_existing(directory / "ledger.wal");
    const auto size = file.size();
    REQUIRE(size < 1024U * 1024U);
    Bytes bytes(static_cast<std::size_t>(size));
    const auto got = file.read_exact(0, bytes);
    REQUIRE(got.bytes_read == bytes.size() && !got.eof);
    return bytes;
}

Fixture make_fixture(TestRoot& root, bool torn) {
    auto directory = root.next_path();
    // These are a previously synced test prefix, not real terminal client
    // acknowledgements: the engine coordinator is deliberately not involved.
    {
        auto initial = Journal::initialize(directory, 1000);
        initial.journal->append(durable_records);
        initial.journal->sync();
        initial.journal->close();
    }
    directory = fs::canonical(directory);
    auto expected = encoded(WalRecord{0, WalGenesis{1000}});
    for (const auto& record : durable_records) {
        append_bytes(expected, encoded(record));
    }
    REQUIRE(expected.size() == old_prefix_size);
    REQUIRE(read_native(directory) == expected);
    auto original = expected;
    if (torn) {
        auto tail = encoded(pending_record);
        REQUIRE(tail_size < tail.size());
        tail.resize(tail_size);
        auto lock = LedgerLock::acquire(directory);
        auto file = DurableFile::open_existing(directory / "ledger.wal");
        file.write_all(file.size(), tail);
        file.sync(); // physically present incomplete bytes, not a record/ack
        append_bytes(original, tail);
    }
    REQUIRE(read_native(directory) == original);
    return Fixture{std::move(directory), std::move(expected), std::move(original), torn};
}

void check_prefix_state(const RecoveryResult& result, std::uint64_t scanned_size, bool repaired) {
    REQUIRE(result.ledger != nullptr);
    REQUIRE(result.scanned_size == scanned_size);
    REQUIRE(result.valid_end == old_prefix_size);
    REQUIRE(result.repaired_tail == repaired);
    const auto info = result.ledger->info();
    REQUIRE(info.supply == 1000 && info.account_count == 2 &&
            info.mutation_count == 3 && info.sequence == 3);
    REQUIRE(result.ledger->balance(0) == 900 && result.ledger->balance(7) == 100);
    const domain::Mutation create{id(1), domain::CreateAccount{7}};
    const domain::Mutation rejected{id(2), domain::Transfer{7, 0, 10}};
    const domain::Mutation fund{id(3), domain::Transfer{0, 7, 100}};
    const auto one = result.ledger->outcome(id(1));
    const auto two = result.ledger->outcome(id(2));
    const auto three = result.ledger->outcome(id(3));
    REQUIRE(one && one->sequence == 1 && one->status == domain::Status::applied &&
            one->mutation == create);
    REQUIRE(two && two->sequence == 2 && two->status == domain::Status::insufficient_funds &&
            two->mutation == rejected);
    REQUIRE(three && three->sequence == 3 && three->status == domain::Status::applied &&
            three->mutation == fund);
    REQUIRE(!result.ledger->outcome(id(4)));
    const auto replay = result.ledger->classify(rejected);
    REQUIRE(replay.replayed && replay.sequence == 2 &&
            replay.status == domain::Status::insufficient_funds && !replay.needs_record);
}

bool lock_busy(const fs::path& directory) noexcept {
    try {
        (void)LedgerLock::acquire(directory);
    } catch (const LedgerLockBusy&) {
        return true;
    } catch (...) {
    }
    return false;
}

enum class MutationKind { none, grow_on_size, shrink_after_snapshot, grow_on_probe };

struct MutationPlan {
    MutationKind kind = MutationKind::none;
    std::size_t selected_size_call = 0;
    std::uint64_t expected_size = 0;
    std::uint64_t shrink_to = 0;
};

struct NativeProbe {
    fs::path directory;
    MutationPlan plan;
    std::size_t size_calls = 0;
    std::size_t mutation_count = 0;
    std::optional<std::uint64_t> before_size;
    std::optional<std::uint64_t> after_size;
    bool close_saw_lock = false;
    bool destroy_saw_lock = false;
};

// Test-only observer/controlled physical size-change decorator. Owns the SAME
// NativeFileOps handle, including on Windows (where a second writer is denied).
// All read/size results come from actual native I/O. shrink_after_snapshot
// changes the real file immediately after observing its old native size to
// model a stale snapshot; it never invents an EOF or arbitrary size.
class ProbedNativeFile final : public FileOps {
public:
    ProbedNativeFile(std::unique_ptr<FileOps> native, std::shared_ptr<NativeProbe> probe)
        : native_(std::move(native)), probe_(std::move(probe)) {}
    ~ProbedNativeFile() noexcept override {
        probe_->destroy_saw_lock = lock_busy(probe_->directory);
    }

    ReadResult read_exact(std::uint64_t offset, std::span<std::byte> bytes) override {
        if (probe_->plan.kind == MutationKind::grow_on_probe &&
            probe_->mutation_count == 0 && offset == probe_->plan.expected_size && bytes.size() == 1) {
            (void)grow();
        }
        return native_->read_exact(offset, bytes);
    }

    void write_all(std::uint64_t offset, std::span<const std::byte> bytes) override {
        native_->write_all(offset, bytes);
    }

    std::uint64_t size() const override {
        ++probe_->size_calls;
        if (probe_->plan.kind == MutationKind::grow_on_size &&
            probe_->size_calls == probe_->plan.selected_size_call) {
            return grow();
        }
        const auto observed = native_->size();
        if (probe_->plan.kind == MutationKind::shrink_after_snapshot && probe_->size_calls == 1) {
            REQUIRE(probe_->mutation_count == 0 && observed == probe_->plan.expected_size &&
                    probe_->plan.shrink_to < observed);
            probe_->before_size = observed;
            native_->truncate(probe_->plan.shrink_to);
            probe_->after_size = native_->size();
            REQUIRE(probe_->after_size == probe_->plan.shrink_to);
            ++probe_->mutation_count;
            // Return the size actually observed before the real truncation.
        }
        return observed;
    }

    void truncate(std::uint64_t size) override { native_->truncate(size); }
    void sync() override { native_->sync(); }
    void close() override {
        probe_->close_saw_lock = lock_busy(probe_->directory);
        native_->close();
    }

private:
    std::uint64_t grow() const {
        REQUIRE(probe_->mutation_count == 0);
        const auto previous = native_->size();
        REQUIRE(previous == probe_->plan.expected_size);
        probe_->before_size = previous;
        // A genuine one-byte magic prefix: subsequent unmodified recovery may
        // repair it, but the currently scanning snapshot must fail closed.
        constexpr std::array extra{std::byte{0x4c}};
        native_->write_all(previous, extra);
        const auto current = native_->size();
        probe_->after_size = current;
        REQUIRE(current == previous + 1U);
        ++probe_->mutation_count;
        return current;
    }

    std::unique_ptr<FileOps> native_;
    std::shared_ptr<NativeProbe> probe_;
};

struct NamespaceFault {
    std::size_t ordinal;
    FaultEffect effect; // before or after_full of actual directory barrier
};

struct NamespaceEvent {
    fs::path path;
    bool after_file_sync = false;
    bool native_completed = false;
    std::optional<DirectorySyncResult> result;
    std::optional<std::error_code> error;
};

struct NamespaceTrace {
    fs::path directory;
    std::optional<NamespaceFault> fault;
    std::vector<NamespaceEvent> events;
};

DirectorySyncResult expected_namespace_result() {
#ifdef _WIN32
    return DirectorySyncResult::unsupported_on_windows;
#else
    return DirectorySyncResult::synced;
#endif
}

struct Run {
    // All state and the callable's captures outlive Journal.
    std::shared_ptr<FaultScriptState> script;
    std::shared_ptr<NamespaceTrace> directories;
    std::shared_ptr<NativeProbe> native;
    std::unique_ptr<Journal> journal;
};

Run make_run(const Fixture& fixture, std::span<const FaultStep> steps = {},
             std::optional<NamespaceFault> namespace_fault = std::nullopt,
             MutationPlan mutation = {}) {
    auto script = std::make_shared<FaultScriptState>(steps);
    auto directories = std::make_shared<NamespaceTrace>();
    directories->directory = fs::canonical(fixture.directory / ".");
    directories->fault = namespace_fault;
    auto native = std::make_shared<NativeProbe>();
    native->directory = directories->directory;
    native->plan = mutation;

    auto lock = LedgerLock::acquire(directories->directory);
    REQUIRE(lock.owns_lock());
    auto real = std::make_unique<NativeFileOps>(
        DurableFile::open_existing(directories->directory / "ledger.wal"));
    auto observed = std::make_unique<ProbedNativeFile>(std::move(real), native);
    auto faulted = std::make_unique<FaultFileOps>(std::move(observed), script);

    auto barrier = [script, directories](const fs::path& path) {
        const auto ordinal = directories->events.size() + 1;
        REQUIRE(ordinal <= 2);
        REQUIRE(path == (ordinal == 1 ? directories->directory
                                      : directories->directory.parent_path()));
        const auto trace = script->trace();
        REQUIRE(!trace.empty());
        const auto& file_sync = trace.back();
        const bool synced = file_sync.op == FileOp::sync &&
                            file_sync.outcome == TraceOutcome::forwarded &&
                            file_sync.delegate_completed;
        REQUIRE(synced);
        auto& event = directories->events.emplace_back();
        event.path = path;
        event.after_file_sync = synced;
        const bool inject = directories->fault && directories->fault->ordinal == ordinal;
        if (inject && directories->fault->effect == FaultEffect::before) {
            event.error = namespace_error;
            throw std::system_error(namespace_error, "scripted namespace failure before barrier");
        }
        const auto result = sync_directory(path);
        REQUIRE(result == expected_namespace_result());
        event.native_completed = true;
        event.result = result;
        if (inject && directories->fault->effect == FaultEffect::after_full) {
            event.error = namespace_error;
            throw std::system_error(namespace_error, "scripted namespace failure after barrier");
        }
        return result;
    };
    auto journal = JournalTestAccess::make(std::move(lock), std::move(faulted),
                                           directories->directory, std::move(barrier));
    REQUIRE(journal->state() == JournalState::recovery_required);
    return {std::move(script), std::move(directories), std::move(native), std::move(journal)};
}

void check_forwarded(const FaultTraceEvent& event, std::size_t ordinal, FileOp op,
                     std::optional<std::uint64_t> offset = std::nullopt,
                     std::optional<std::size_t> count = std::nullopt) {
    REQUIRE(event.ordinal == ordinal && event.op == op && event.offset == offset &&
            event.count == count && event.outcome == TraceOutcome::forwarded &&
            event.delegate_completed && !event.scripted_effect && !event.error);
}

void same_forwarded(const FaultTraceEvent& actual, const FaultTraceEvent& expected) {
    check_forwarded(actual, expected.ordinal, expected.op, expected.offset, expected.count);
    REQUIRE(expected.outcome == TraceOutcome::forwarded && expected.delegate_completed);
    REQUIRE(actual.transferred == expected.transferred && actual.eof == expected.eof &&
            actual.size_result == expected.size_result);
}

void check_prefix(std::span<const FaultTraceEvent> trace,
                  std::span<const FaultTraceEvent> baseline, std::size_t count) {
    REQUIRE(trace.size() >= count && baseline.size() >= count);
    for (std::size_t i = 0; i < count; ++i) {
        same_forwarded(trace[i], baseline[i]);
    }
}

void check_closed(Run& run) {
    const auto before = run.script->trace().size();
    run.journal->close();
    REQUIRE(run.journal->state() == JournalState::closed);
    const auto trace = run.script->trace();
    REQUIRE(trace.size() == before + 1);
    check_forwarded(trace.back(), before + 1, FileOp::close);
    REQUIRE(run.script->script_complete() && !run.script->trace_overflow());
    REQUIRE(run.native->close_saw_lock && run.native->destroy_saw_lock &&
            !lock_busy(run.native->directory));
}

void check_no_publication(Run& run, bool poisoned) {
    REQUIRE(run.journal->state() == (poisoned ? JournalState::poisoned
                                             : JournalState::recovery_required));
    const auto before = run.script->trace().size();
    const auto namespace_before = run.directories->events.size();
    const std::array next{pending_record};
    expect_logic([&] { run.journal->append(next); });
    expect_logic([&] { run.journal->sync(); });
    expect_logic([&] { (void)run.journal->append_offset(); });
    expect_logic([&] { (void)run.journal->last_sequence(); });
    if (poisoned) {
        std::array<std::byte, 1> buffer{};
        expect_logic([&] { (void)run.journal->size(); });
        expect_logic([&] { (void)run.journal->read_exact(0, buffer); });
    }
    REQUIRE(run.script->trace().size() == before);
    REQUIRE(run.directories->events.size() == namespace_before);
}

void close_and_verify_reopen(Run& run, const Fixture& fixture, const Bytes& expected_raw) {
    check_closed(run);
    REQUIRE(read_native(fixture.directory) == expected_raw);
    auto reopened = Journal::open_existing(fixture.directory);
    auto recovered = RecoveryScanner::recover(*reopened);
    check_prefix_state(recovered, expected_raw.size(), expected_raw.size() > old_prefix_size);
    REQUIRE(reopened->state() == JournalState::ready &&
            reopened->append_offset() == old_prefix_size && reopened->last_sequence() == 3);
    reopened->close();
    REQUIRE(read_native(fixture.directory) == fixture.durable_prefix);
}

struct Baseline {
    std::vector<FaultTraceEvent> trace;
    std::uint64_t scanned_size;
};

Baseline baseline(TestRoot& root, bool torn) {
    const auto fixture = make_fixture(root, torn);
    auto run = make_run(fixture);
    auto recovered = RecoveryScanner::recover(*run.journal);
    const auto size = fixture.original.size();
    check_prefix_state(recovered, size, torn);
    REQUIRE(run.journal->state() == JournalState::ready &&
            run.journal->append_offset() == old_prefix_size && run.journal->last_sequence() == 3);
    REQUIRE(run.script->script_complete() && !run.script->trace_overflow());
    const auto trace = run.script->trace();
    std::size_t next = 0;
    const auto expect_size = [&] {
        REQUIRE(next < trace.size());
        check_forwarded(trace[next], next + 1, FileOp::size);
        REQUIRE(trace[next].size_result == size && !trace[next].eof && !trace[next].transferred);
        ++next;
    };
    const auto expect_read = [&](std::uint64_t offset, std::size_t count, bool eof) {
        REQUIRE(next < trace.size());
        check_forwarded(trace[next], next + 1, FileOp::read, offset, count);
        REQUIRE(trace[next].eof == eof);
        REQUIRE(trace[next].transferred == (eof ? 0U : count));
        ++next;
    };
    expect_size();
    for (const auto offset : complete_offsets) {
        expect_read(offset, std::min<std::size_t>(wal_max_frame_size, size - offset), false);
    }
    if (torn) {
        expect_read(old_prefix_size, tail_size, false);
    }
    expect_read(size, 1, true); // genuine physical EOF proof, never a fake fault
    expect_size();            // scanner's unchanged-size check
    expect_size();            // private finish's unchanged-size recheck
    if (torn) {
        REQUIRE(next < trace.size());
        check_forwarded(trace[next], next + 1, FileOp::truncate, old_prefix_size);
        ++next;
    }
    REQUIRE(next < trace.size());
    check_forwarded(trace[next], next + 1, FileOp::sync);
    ++next;
    REQUIRE(next == trace.size()); // no extra read/write/truncate/sync
    REQUIRE(run.directories->events.size() == 2);
    for (std::size_t i = 0; i < 2; ++i) {
        const auto& event = run.directories->events[i];
        REQUIRE(event.path == (i == 0 ? fixture.directory : fixture.directory.parent_path()));
        REQUIRE(event.after_file_sync && event.native_completed &&
                event.result == expected_namespace_result() && !event.error);
    }
    Baseline result{{trace.begin(), trace.end()}, size};
    check_closed(run);
    REQUIRE(read_native(fixture.directory) == fixture.durable_prefix);
    return result;
}

FaultStep step_for(const FaultTraceEvent& event, FaultEffect effect,
                   std::size_t prefix = 0) {
    return {event.ordinal, event.op, effect, prefix, file_error, {}};
}

void check_injected(const Run& run, const Baseline& base, const FaultStep& step) {
    const auto trace = run.script->trace();
    REQUIRE(run.script->script_complete() && !run.script->trace_overflow());
    REQUIRE(step.ordinal > 0 && step.ordinal <= base.trace.size());
    REQUIRE(trace.size() == step.ordinal); // nothing followed the failure
    check_prefix(trace, base.trace, step.ordinal - 1);
    const auto& actual = trace.back();
    const auto& expected = base.trace[step.ordinal - 1];
    REQUIRE(actual.ordinal == step.ordinal && actual.op == step.op &&
            actual.offset == expected.offset && actual.count == expected.count &&
            actual.scripted_effect == step.effect && actual.error == file_error &&
            actual.outcome == TraceOutcome::injected_failure);
    REQUIRE(actual.delegate_completed == (step.effect != FaultEffect::before));
    if (step.effect == FaultEffect::before) {
        REQUIRE(!actual.eof && !actual.size_result);
        if (actual.count) {
            REQUIRE(actual.transferred == 0);
        } else {
            REQUIRE(!actual.transferred);
        }
    } else if (step.op == FileOp::read) {
        REQUIRE(actual.eof == false && actual.transferred ==
            (step.effect == FaultEffect::after_prefix ? step.prefix_bytes : *expected.count));
    } else if (step.op == FileOp::size) {
        REQUIRE(actual.size_result == expected.size_result);
    }
    REQUIRE(run.directories->events.empty());
}

void run_file_failure(TestRoot& root, bool torn, const Baseline& base,
                      const FaultStep& step, bool expected_repaired) {
    const auto fixture = make_fixture(root, torn);
    const std::array steps{step};
    auto run = make_run(fixture, steps);
    expect_system(file_error, [&] { (void)RecoveryScanner::recover(*run.journal); });
    check_injected(run, base, step);
    check_no_publication(run, true);
    REQUIRE(run.native->mutation_count == 0);
    close_and_verify_reopen(run, fixture,
                            expected_repaired ? fixture.durable_prefix : fixture.original);
}

void reads() {
    TestRoot root;
    std::size_t injected = 0;
    for (const bool torn : {false, true}) {
        const auto base = baseline(root, torn);
        for (const auto& event : base.trace) {
            if (event.op == FileOp::size) {
                for (const auto effect : {FaultEffect::before, FaultEffect::after_full}) {
                    run_file_failure(root, torn, base, step_for(event, effect), false);
                    ++injected;
                }
            } else if (event.op == FileOp::read) {
                // Both full frame/lookahead reads and the exact EOF probe can
                // fail before the delegate. Full native reads can also fail
                // after a real prefix/full effect.
                run_file_failure(root, torn, base, step_for(event, FaultEffect::before), false);
                ++injected;
                if (event.eof == true) {
                    // A zero-byte native EOF makes after_full unsatisfied, not
                    // injected. Baseline above is the genuine EOF control.
                    REQUIRE(event.count == 1 && event.transferred == 0);
                    continue;
                }
                REQUIRE(event.count && *event.count > 1 && event.transferred == event.count);
                run_file_failure(root, torn, base, step_for(event, FaultEffect::after_prefix, 1), false);
                ++injected;
                if (*event.count > 2) {
                    run_file_failure(root, torn, base,
                                     step_for(event, FaultEffect::after_prefix, *event.count - 1), false);
                    ++injected;
                }
                run_file_failure(root, torn, base, step_for(event, FaultEffect::after_full), false);
                ++injected;
            }
        }
    }
    REQUIRE(injected == 50);
    std::cout << "reads: " << injected
              << " exact native read/size faults consumed; no EOF misclassification or repair/sync; genuine EOF controls passed\n";
}

void repair() {
    TestRoot root;
    std::size_t injected = 0;
    for (const bool torn : {false, true}) {
        const auto base = baseline(root, torn);
        for (const auto& event : base.trace) {
            if (event.op != FileOp::truncate && event.op != FileOp::sync) {
                continue;
            }
            for (const auto effect : {FaultEffect::before, FaultEffect::after_full}) {
                // A failed truncate can leave the old physical tail (before)
                // or the shorter valid prefix (after); any sync fault in a
                // torn run occurs after the actual permitted truncation.
                const bool expected_repaired =
                    torn && (event.op == FileOp::sync || effect == FaultEffect::after_full);
                run_file_failure(root, torn, base, step_for(event, effect), expected_repaired);
                ++injected;
            }
        }
    }
    REQUIRE(injected == 6);
    std::cout << "repair: " << injected
              << " actual truncate/sync before/after effects fail closed; clean always syncs, prior receipts survive reopen\n";
}

void namespace_barriers() {
    TestRoot root;
    std::size_t injected = 0;
    for (const bool torn : {false, true}) {
        const auto base = baseline(root, torn);
        for (const std::size_t ordinal : {1U, 2U}) {
            for (const auto effect : {FaultEffect::before, FaultEffect::after_full}) {
                const auto fixture = make_fixture(root, torn);
                auto run = make_run(fixture, {}, NamespaceFault{ordinal, effect});
                expect_system(namespace_error, [&] { (void)RecoveryScanner::recover(*run.journal); });
                REQUIRE(run.script->script_complete() && !run.script->trace_overflow());
                REQUIRE(run.script->trace().size() == base.trace.size());
                check_prefix(run.script->trace(), base.trace, base.trace.size());
                REQUIRE(run.directories->events.size() == ordinal);
                for (std::size_t i = 0; i < ordinal; ++i) {
                    const auto& event = run.directories->events[i];
                    const bool failed = i + 1 == ordinal;
                    REQUIRE(event.path == (i == 0 ? fixture.directory : fixture.directory.parent_path()));
                    REQUIRE(event.after_file_sync && event.error ==
                            (failed ? std::optional{namespace_error} : std::nullopt));
                    const bool completed = !failed || effect == FaultEffect::after_full;
                    REQUIRE(event.native_completed == completed);
                    REQUIRE(event.result == (completed ? std::optional{expected_namespace_result()}
                                                       : std::nullopt));
                }
                check_no_publication(run, true);
                close_and_verify_reopen(run, fixture, fixture.durable_prefix);
                ++injected;
            }
        }
    }
    REQUIRE(injected == 8);
    std::cout << "namespace: " << injected
              << " exact ledger/parent before/after barrier failures follow successful file sync and deny READY\n";
}

void check_snapshot_error(Journal& journal, std::uint64_t boundary) {
    bool rejected = false;
    try {
        (void)RecoveryScanner::recover(journal);
    } catch (const RecoveryError& error) {
        REQUIRE(error.reason() == RecoveryFailure::snapshot_changed &&
                error.offset() == boundary && !error.codec_error());
        rejected = true;
    }
    REQUIRE(rejected);
}

void snapshot() {
    TestRoot root;
    const auto clean = baseline(root, false);
    // Mutate the actual file at the scanner's final size recheck and at the
    // private finish size recheck. Both size results are genuine native size.
    for (const std::size_t size_call : {2U, 3U}) {
        const auto fixture = make_fixture(root, false);
        auto run = make_run(fixture, {}, std::nullopt,
                            MutationPlan{MutationKind::grow_on_size, size_call, clean.scanned_size, 0});
        if (size_call == 2) {
            check_snapshot_error(*run.journal, clean.scanned_size);
        } else {
            bool rejected = false;
            try {
                (void)RecoveryScanner::recover(*run.journal);
            } catch (const FaultScriptError&) {
                throw;
            } catch (const std::runtime_error& error) {
                REQUIRE(std::string_view(error.what()) == "WAL size changed after scan");
                rejected = true;
            }
            REQUIRE(rejected);
        }
        std::size_t ordinal = 0;
        std::size_t seen = 0;
        for (const auto& event : clean.trace) {
            if (event.op == FileOp::size && ++seen == size_call) {
                ordinal = event.ordinal;
                break;
            }
        }
        REQUIRE(ordinal > 0);
        const auto trace = run.script->trace();
        REQUIRE(trace.size() == ordinal && run.script->script_complete());
        check_prefix(trace, clean.trace, ordinal - 1);
        check_forwarded(trace.back(), ordinal, FileOp::size);
        REQUIRE(trace.back().size_result == clean.scanned_size + 1);
        REQUIRE(run.native->mutation_count == 1 && run.native->before_size == clean.scanned_size &&
                run.native->after_size == clean.scanned_size + 1 && run.directories->events.empty());
        check_no_publication(run, size_call == 3);
        auto expected_raw = fixture.durable_prefix;
        expected_raw.push_back(std::byte{0x4c});
        close_and_verify_reopen(run, fixture, expected_raw);
    }

    // Grow the same owned native handle just before the actual one-byte EOF
    // probe; the true read returns a byte, never fake EOF.
    {
        const auto fixture = make_fixture(root, false);
        auto run = make_run(fixture, {}, std::nullopt,
                            MutationPlan{MutationKind::grow_on_probe, 0, clean.scanned_size, 0});
        check_snapshot_error(*run.journal, clean.scanned_size);
        const auto probe = std::find_if(clean.trace.begin(), clean.trace.end(),
            [](const FaultTraceEvent& event) { return event.op == FileOp::read && event.eof == true; });
        REQUIRE(probe != clean.trace.end());
        const auto trace = run.script->trace();
        REQUIRE(trace.size() == probe->ordinal && run.script->script_complete());
        check_prefix(trace, clean.trace, probe->ordinal - 1);
        check_forwarded(trace.back(), probe->ordinal, FileOp::read, clean.scanned_size, 1);
        REQUIRE(trace.back().transferred == 1 && trace.back().eof == false);
        REQUIRE(run.native->mutation_count == 1 && run.native->before_size == clean.scanned_size &&
                run.native->after_size == clean.scanned_size + 1 && run.directories->events.empty());
        check_no_publication(run, false);
        auto expected_raw = fixture.durable_prefix;
        expected_raw.push_back(std::byte{0x4c});
        close_and_verify_reopen(run, fixture, expected_raw);
    }

    // Real short EOF while scanning an older/larger snapshot is not the
    // permitted incomplete-tail condition. Intentionally shrink only the
    // temporary unacknowledged tail immediately after observing native size.
    {
        const auto fixture = make_fixture(root, true);
        auto run = make_run(fixture, {}, std::nullopt,
            MutationPlan{MutationKind::shrink_after_snapshot, 0, fixture.original.size(), old_prefix_size});
        check_snapshot_error(*run.journal, old_prefix_size);
        const auto trace = run.script->trace();
        REQUIRE(trace.size() == 2 && run.script->script_complete());
        check_forwarded(trace[0], 1, FileOp::size);
        REQUIRE(trace[0].size_result == fixture.original.size());
        check_forwarded(trace[1], 2, FileOp::read, 0, wal_max_frame_size);
        REQUIRE(trace[1].transferred == old_prefix_size && trace[1].eof == true);
        REQUIRE(run.native->mutation_count == 1 && run.native->before_size == fixture.original.size() &&
                run.native->after_size == old_prefix_size && run.directories->events.empty());
        check_no_publication(run, false);
        close_and_verify_reopen(run, fixture, fixture.durable_prefix);
    }
    std::cout << "snapshot: genuine growth at both size checks and EOF probe, actual short EOF after stale size; no scanner repair/sync or READY\n";
}

} // namespace

int main(int argc, char** argv) {
    try {
        const std::string_view selected = argc == 2 ? std::string_view(argv[1]) : "all";
        if (selected == "all" || selected == "reads") {
            reads();
        }
        if (selected == "all" || selected == "repair") {
            repair();
        }
        if (selected == "all" || selected == "namespace") {
            namespace_barriers();
        }
        if (selected == "all" || selected == "snapshot") {
            snapshot();
        }
        REQUIRE(selected == "all" || selected == "reads" || selected == "repair" ||
                selected == "namespace" || selected == "snapshot");
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "recovery fault gate failed: " << error.what() << '\n';
        return 1;
    }
}
