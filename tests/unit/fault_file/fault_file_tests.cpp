#include "fault_file_ops.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <filesystem>
#include <future>
#include <iostream>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#ifdef __linux__
#include <cerrno>
#include <csignal>
#include <sys/resource.h>
#endif

namespace {

using namespace ledgerforge::test_support;
using namespace ledgerforge::storage;
using namespace std::chrono_literals;
namespace fs = std::filesystem;
using Bytes = std::vector<std::byte>;

static_assert(std::is_nothrow_destructible_v<FaultFileOps>);
static_assert(!std::is_copy_constructible_v<FaultFileOps>);

void check(bool value, const char* expression, int line) {
    if (!value) {
        throw std::runtime_error(std::string("line ") + std::to_string(line) +
                                 ": " + expression);
    }
}
#define REQUIRE(expr) check(static_cast<bool>(expr), #expr, __LINE__)

const auto programmed_error = std::make_error_code(std::errc::no_space_on_device);
const auto other_error = std::make_error_code(std::errc::permission_denied);

template <class Fn>
void expect_system(std::error_code expected, Fn&& fn) {
    try {
        std::forward<Fn>(fn)();
    } catch (const std::system_error& error) {
        REQUIRE(error.code() == expected);
        return;
    }
    throw std::runtime_error("expected std::system_error");
}

template <class Exception, class Fn>
void expect_exception(Fn&& fn) {
    try {
        std::forward<Fn>(fn)();
    } catch (const Exception&) {
        return;
    }
    throw std::runtime_error("expected exception");
}

Bytes bytes(std::initializer_list<unsigned> values) {
    Bytes out;
    for (auto v : values) {
        REQUIRE(v <= 255);
        out.push_back(std::byte{static_cast<unsigned char>(v)});
    }
    return out;
}

class TempFile final {
public:
    TempFile() {
        const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
        for (int attempt = 0; attempt < 100; ++attempt) {
            auto path = fs::temp_directory_path() /
                        ("ledgerforge-fault-file-" + std::to_string(now) + "-" +
                         std::to_string(attempt));
            if (fs::create_directory(path)) {
                root_ = std::move(path);
                file_ = root_ / "synthetic.wal";
                return;
            }
        }
        throw std::runtime_error("could not create isolated fault test directory");
    }
    ~TempFile() noexcept {
        std::error_code error;
        fs::remove(file_, error);
        fs::remove(root_, error);
    }
    TempFile(const TempFile&) = delete;
    TempFile& operator=(const TempFile&) = delete;
    [[nodiscard]] const fs::path& path() const noexcept { return file_; }
private:
    fs::path root_;
    fs::path file_;
};

FaultStep fault(std::size_t ordinal, FileOp op, FaultEffect effect,
                std::size_t prefix = 0, std::error_code error = programmed_error) {
    return {ordinal, op, effect, prefix, error, {}};
}
FaultStep pause(std::size_t ordinal, std::shared_ptr<SyncBarrier> barrier) {
    return {ordinal, FileOp::sync, FaultEffect::pause_before_sync, 0, {}, std::move(barrier)};
}
std::shared_ptr<FaultScriptState> plan(std::initializer_list<FaultStep> steps,
                                       std::size_t trace_limit = 512) {
    return std::make_shared<FaultScriptState>(
        std::span<const FaultStep>{steps.begin(), steps.size()}, trace_limit);
}

std::unique_ptr<FileOps> native_file(const TempFile& file, std::span<const std::byte> initial = {}) {
    auto handle = DurableFile::create_new(file.path());
    handle.write_all(0, initial);
    return std::make_unique<NativeFileOps>(std::move(handle));
}

Bytes read_all(FileOps& ops, std::size_t length) {
    Bytes buffer(length, std::byte{0xff});
    auto got = ops.read_exact(0, buffer);
    REQUIRE(got.bytes_read == length && !got.eof);
    return buffer;
}

void check_event(const FaultTraceEvent& event, std::size_t ordinal, FileOp op,
                 TraceOutcome outcome, bool delegate_completed) {
    REQUIRE(event.ordinal == ordinal);
    REQUIRE(event.op == op);
    REQUIRE(event.outcome == outcome);
    REQUIRE(event.delegate_completed == delegate_completed);
}

void test_forward() {
    TempFile file;
    auto state = plan({});
    {
        FaultFileOps ops(native_file(file), state);
        REQUIRE(ops.size() == 0);
        ops.write_all(0, bytes({1, 2, 3}));
        auto buf = bytes({0xff, 0xff, 0xff, 0xff});
        const auto result = ops.read_exact(0, buf);
        REQUIRE(result.bytes_read == 3 && result.eof);
        REQUIRE(buf == bytes({1, 2, 3, 0xff}));
        const auto empty = ops.read_exact(100, std::span<std::byte>{});
        REQUIRE(empty.bytes_read == 0 && !empty.eof);
        ops.truncate(2);
        ops.sync();
        ops.close();
        ops.close();
    }
    REQUIRE(state->script_complete());
    const auto t = state->trace();
    REQUIRE(t.size() == 8);
    check_event(t[0], 1, FileOp::size, TraceOutcome::forwarded, true);
    REQUIRE(t[0].size_result == 0);
    check_event(t[1], 2, FileOp::write, TraceOutcome::forwarded, true);
    REQUIRE(t[1].offset == 0 && t[1].count == 3 && t[1].transferred == 3);
    check_event(t[2], 3, FileOp::read, TraceOutcome::forwarded, true);
    REQUIRE(t[2].count == 4 && t[2].transferred == 3 && t[2].eof == true);
    REQUIRE(t[3].transferred == 0 && t[3].eof == false);
    check_event(t[4], 5, FileOp::truncate, TraceOutcome::forwarded, true);
    REQUIRE(t[4].offset == 2);
    check_event(t[5], 6, FileOp::sync, TraceOutcome::forwarded, true);
    check_event(t[6], 7, FileOp::close, TraceOutcome::forwarded, true);
    check_event(t[7], 8, FileOp::close, TraceOutcome::forwarded, true);
    NativeFileOps reopened(DurableFile::open_existing(file.path()));
    REQUIRE(read_all(reopened, 2) == bytes({1, 2}));
}

#ifdef __linux__
// Confined to this test process and the temporary file; force actual pwrite
// EFBIG at the native boundary, restore the original soft limit and signal.
class FileSizeLimit final {
public:
    FileSizeLimit() {
        if (::getrlimit(RLIMIT_FSIZE, &limit_) != 0) {
            throw std::system_error(errno, std::generic_category(), "getrlimit");
        }
        struct sigaction action{};
        action.sa_handler = SIG_IGN;
        if (::sigemptyset(&action.sa_mask) != 0 ||
            ::sigaction(SIGXFSZ, &action, &signal_) != 0) {
            throw std::system_error(errno, std::generic_category(), "sigaction");
        }
        auto zero = limit_;
        zero.rlim_cur = 0;
        if (::setrlimit(RLIMIT_FSIZE, &zero) != 0) {
            const auto code = errno;
            (void)::sigaction(SIGXFSZ, &signal_, nullptr);
            throw std::system_error(code, std::generic_category(), "setrlimit");
        }
    }
    ~FileSizeLimit() noexcept {
        const auto a = ::setrlimit(RLIMIT_FSIZE, &limit_);
        const auto b = ::sigaction(SIGXFSZ, &signal_, nullptr);
        if (a != 0 || b != 0) std::terminate();
    }
    FileSizeLimit(const FileSizeLimit&) = delete;
    FileSizeLimit& operator=(const FileSizeLimit&) = delete;
private:
    struct rlimit limit_{};
    struct sigaction signal_{};
};
#endif

void test_writes() {
    TempFile file;
    auto state = plan({
        fault(1, FileOp::write, FaultEffect::before),
        fault(3, FileOp::write, FaultEffect::after_prefix, 2),
        fault(5, FileOp::write, FaultEffect::after_full),
        fault(7, FileOp::write, FaultEffect::before), // empty write also fails
    });
    {
        FaultFileOps ops(native_file(file, bytes({1, 2, 3, 4})), state);
        expect_system(programmed_error, [&] { ops.write_all(0, bytes({9, 9})); });
        REQUIRE(read_all(ops, 4) == bytes({1, 2, 3, 4}));
        expect_system(programmed_error, [&] { ops.write_all(1, bytes({8, 7, 6})); });
        REQUIRE(read_all(ops, 4) == bytes({1, 8, 7, 4}));
        expect_system(programmed_error, [&] { ops.write_all(4, bytes({5, 6})); });
        REQUIRE(read_all(ops, 6) == bytes({1, 8, 7, 4, 5, 6}));
        expect_system(programmed_error, [&] { ops.write_all(6, {}); });
        ops.close();
    }
    REQUIRE(state->script_complete());
    const auto t = state->trace();
    check_event(t[0], 1, FileOp::write, TraceOutcome::injected_failure, false);
    REQUIRE(t[0].transferred == 0 && t[0].error == programmed_error);
    check_event(t[2], 3, FileOp::write, TraceOutcome::injected_failure, true);
    REQUIRE(t[2].offset == 1 && t[2].count == 3 && t[2].transferred == 2);
    check_event(t[4], 5, FileOp::write, TraceOutcome::injected_failure, true);
    REQUIRE(t[4].offset == 4 && t[4].count == 2 && t[4].transferred == 2);
    REQUIRE(t[6].count == 0 && t[6].transferred == 0);
    NativeFileOps reopened(DurableFile::open_existing(file.path()));
    REQUIRE(read_all(reopened, 6) == bytes({1, 8, 7, 4, 5, 6}));

    // A real native range error supersedes the scripted failure and leaves
    // actual byte effects unknown; the matched injection was unsatisfied.
    TempFile bad_range;
    auto range_state = plan({fault(1, FileOp::write, FaultEffect::after_full)});
    FaultFileOps range_ops(native_file(bad_range), range_state);
    expect_exception<std::out_of_range>([&] {
        range_ops.write_all(std::numeric_limits<std::uint64_t>::max(), bytes({1}));
    });
    REQUIRE(!range_state->script_complete());
    check_event(range_state->trace()[0], 1, FileOp::write,
                TraceOutcome::delegate_failure, false);
    REQUIRE(!range_state->trace()[0].transferred && !range_state->trace()[0].error);
    REQUIRE(range_ops.size() == 0);

#ifdef __linux__
    TempFile bad_native;
    auto native_state = plan({fault(1, FileOp::write, FaultEffect::after_prefix, 1)});
    FaultFileOps native_ops(native_file(bad_native), native_state);
    const auto efbig = std::error_code(EFBIG, std::generic_category());
    {
        FileSizeLimit limit;
        expect_system(efbig, [&] { native_ops.write_all(0, bytes({1, 2})); });
    }
    const auto e = native_state->trace()[0];
    check_event(e, 1, FileOp::write, TraceOutcome::delegate_failure, false);
    REQUIRE(e.error == efbig && !e.transferred);
    REQUIRE(!native_state->script_complete() && native_ops.size() == 0);
    native_ops.write_all(0, bytes({3}));
    REQUIRE(read_all(native_ops, 1) == bytes({3}));
#endif
}

void test_reads() {
    TempFile file;
    auto state = plan({
        fault(1, FileOp::read, FaultEffect::before),
        fault(2, FileOp::read, FaultEffect::after_prefix, 2),
        fault(3, FileOp::read, FaultEffect::after_full),
        fault(4, FileOp::read, FaultEffect::after_prefix, 4),
    });
    FaultFileOps ops(native_file(file, bytes({1, 2, 3, 4, 5})), state);
    auto buf = bytes({0xff, 0xff, 0xff, 0xff});
    expect_system(programmed_error, [&] { (void)ops.read_exact(0, buf); });
    REQUIRE(buf == bytes({0xff, 0xff, 0xff, 0xff}));
    expect_system(programmed_error, [&] { (void)ops.read_exact(1, buf); });
    REQUIRE(buf == bytes({2, 3, 0xff, 0xff}));
    expect_system(programmed_error, [&] { (void)ops.read_exact(0, buf); });
    REQUIRE(buf == bytes({1, 2, 3, 4}));
    auto large = bytes({0xff, 0xff, 0xff, 0xff, 0xff, 0xff});
    const auto eof = ops.read_exact(3, large);
    REQUIRE(eof.bytes_read == 2 && eof.eof);
    REQUIRE(large == bytes({4, 5, 0xff, 0xff, 0xff, 0xff}));
    REQUIRE(!state->script_complete()); // Native EOF prevented exact programmed prefix.
    const auto t = state->trace();
    check_event(t[0], 1, FileOp::read, TraceOutcome::injected_failure, false);
    REQUIRE(t[0].transferred == 0 && !t[0].eof);
    check_event(t[1], 2, FileOp::read, TraceOutcome::injected_failure, true);
    REQUIRE(t[1].transferred == 2 && t[1].eof == false);
    check_event(t[2], 3, FileOp::read, TraceOutcome::injected_failure, true);
    REQUIRE(t[2].transferred == 4 && t[2].eof == false);
    check_event(t[3], 4, FileOp::read, TraceOutcome::native_short_read, true);
    REQUIRE(t[3].transferred == 2 && t[3].eof == true && !t[3].error);
    REQUIRE(read_all(ops, 5) == bytes({1, 2, 3, 4, 5}));
}

void test_effects() {
    TempFile file;
    auto state = plan({
        fault(1, FileOp::truncate, FaultEffect::before),
        fault(3, FileOp::truncate, FaultEffect::after_full),
        fault(5, FileOp::sync, FaultEffect::before),
        fault(6, FileOp::sync, FaultEffect::after_full),
        fault(7, FileOp::size, FaultEffect::before),
        fault(8, FileOp::size, FaultEffect::after_full),
    });
    {
        FaultFileOps ops(native_file(file, bytes({1, 2, 3, 4})), state);
        expect_system(programmed_error, [&] { ops.truncate(2); });
        REQUIRE(ops.size() == 4);
        expect_system(programmed_error, [&] { ops.truncate(2); });
        REQUIRE(ops.size() == 2);
        expect_system(programmed_error, [&] { ops.sync(); });
        expect_system(programmed_error, [&] { ops.sync(); });
        expect_system(programmed_error, [&] { (void)std::as_const(ops).size(); });
        expect_system(programmed_error, [&] { (void)std::as_const(ops).size(); });
        ops.close();
    }
    REQUIRE(state->script_complete());
    const auto t = state->trace();
    check_event(t[0], 1, FileOp::truncate, TraceOutcome::injected_failure, false);
    REQUIRE(t[0].offset == 2);
    check_event(t[2], 3, FileOp::truncate, TraceOutcome::injected_failure, true);
    check_event(t[4], 5, FileOp::sync, TraceOutcome::injected_failure, false);
    check_event(t[5], 6, FileOp::sync, TraceOutcome::injected_failure, true);
    check_event(t[6], 7, FileOp::size, TraceOutcome::injected_failure, false);
    REQUIRE(!t[6].size_result);
    check_event(t[7], 8, FileOp::size, TraceOutcome::injected_failure, true);
    REQUIRE(t[7].size_result == 2);
    NativeFileOps reopened(DurableFile::open_existing(file.path()));
    REQUIRE(reopened.size() == 2);
    REQUIRE(read_all(reopened, 2) == bytes({1, 2}));
}

class TrackingDelegate final : public FileOps {
public:
    TrackingDelegate(std::unique_ptr<FileOps> inner, int& destructs)
        : inner_(std::move(inner)), destructs_(destructs) {}
    ~TrackingDelegate() noexcept override { ++destructs_; }
    ReadResult read_exact(std::uint64_t offset, std::span<std::byte> bytes) override {
        return inner_->read_exact(offset, bytes);
    }
    void write_all(std::uint64_t offset, std::span<const std::byte> bytes) override {
        inner_->write_all(offset, bytes);
    }
    std::uint64_t size() const override { return inner_->size(); }
    void truncate(std::uint64_t size) override { inner_->truncate(size); }
    void sync() override { inner_->sync(); }
    void close() override { inner_->close(); }
private:
    std::unique_ptr<FileOps> inner_;
    int& destructs_;
};

void test_close() {
    for (auto effect : {FaultEffect::before, FaultEffect::after_full}) {
        TempFile file;
        auto state = plan({fault(1, FileOp::close, effect)});
        int destructs = 0;
        {
            FaultFileOps ops(std::make_unique<TrackingDelegate>(
                native_file(file, bytes({7})), destructs), state);
            expect_system(programmed_error, [&] { ops.close(); });
            REQUIRE(destructs == 0);
            if (effect == FaultEffect::before) {
                REQUIRE(ops.size() == 1); // real close did not happen
                // Leave handle open; wrapper destruction must release it.
            } else {
                expect_exception<std::logic_error>([&] { (void)ops.size(); });
                ops.close(); // native close remains idempotent
            }
        }
        REQUIRE(destructs == 1 && state->script_complete());
        check_event(state->trace()[0], 1, FileOp::close, TraceOutcome::injected_failure,
                    effect == FaultEffect::after_full);
        if (effect == FaultEffect::after_full) {
            check_event(state->trace()[1], 2, FileOp::size, TraceOutcome::delegate_failure, false);
        }
        // On Windows a second write-capable handle requires the first closed;
        // on Linux the tracking destructor proves delegate ownership release.
        NativeFileOps reopened(DurableFile::open_existing(file.path()));
        REQUIRE(read_all(reopened, 1) == bytes({7}));
    }
}

// Spy prevents a near-INT64_MAX write from reaching the real file even
// when the regression under test reappears. The adapter must reject first.
class WriteRejectingSpy final : public FileOps {
public:
    WriteRejectingSpy(std::unique_ptr<FileOps> inner, bool& attempted)
        : inner_(std::move(inner)), attempted_(attempted) {}
    ReadResult read_exact(std::uint64_t offset, std::span<std::byte> bytes) override {
        return inner_->read_exact(offset, bytes);
    }
    void write_all(std::uint64_t, std::span<const std::byte>) override {
        attempted_ = true;
        throw std::logic_error("unexpected native write attempt");
    }
    std::uint64_t size() const override { return inner_->size(); }
    void truncate(std::uint64_t size) override { inner_->truncate(size); }
    void sync() override { inner_->sync(); }
    void close() override { inner_->close(); }
private:
    std::unique_ptr<FileOps> inner_;
    bool& attempted_;
};

void test_mismatch() {
    {
        TempFile file;
        auto state = plan({fault(2, FileOp::truncate, FaultEffect::before)});
        {
            FaultFileOps ops(native_file(file), state);
            ops.write_all(0, bytes({1}));
            expect_exception<FaultScriptError>([&] { ops.write_all(1, bytes({2})); });
            expect_exception<FaultScriptError>([&] { ops.truncate(0); });
        }
        REQUIRE(!state->script_complete());
        const auto t = state->trace();
        REQUIRE(t.size() == 3);
        check_event(t[1], 2, FileOp::write, TraceOutcome::script_mismatch, false);
        REQUIRE(t[1].offset == 1 && t[1].count == 1);
        check_event(t[2], 3, FileOp::truncate, TraceOutcome::script_mismatch, false);
        NativeFileOps reopened(DurableFile::open_existing(file.path()));
        REQUIRE(reopened.size() == 1 && read_all(reopened, 1) == bytes({1}));
    }
    for (std::size_t prefix : {std::size_t{2}, std::size_t{3}}) {
        TempFile file;
        auto state = plan({fault(1, FileOp::write, FaultEffect::after_prefix, prefix)});
        {
            FaultFileOps ops(native_file(file, bytes({9})), state);
            expect_exception<FaultScriptError>([&] { ops.write_all(0, bytes({1, 2})); });
        }
        REQUIRE(!state->script_complete());
        check_event(state->trace()[0], 1, FileOp::write, TraceOutcome::script_mismatch, false);
        NativeFileOps reopened(DurableFile::open_existing(file.path()));
        REQUIRE(read_all(reopened, 1) == bytes({9}));
    }
    {
        TempFile file;
        auto state = plan({fault(1, FileOp::read, FaultEffect::after_prefix, 1)});
        FaultFileOps ops(native_file(file, bytes({9})), state);
        auto buf = bytes({0xff});
        expect_exception<FaultScriptError>([&] { (void)ops.read_exact(0, buf); });
        REQUIRE(buf == bytes({0xff}));
    }
    // A valid 1-byte prefix within INT64_MAX must not hide an invalid
    // original 2-byte range. The read regression is safe on real storage.
    constexpr auto near_max = static_cast<std::uint64_t>(
        std::numeric_limits<std::int64_t>::max()) - 1;
    {
        TempFile file;
        auto state = plan({fault(1, FileOp::read, FaultEffect::after_prefix, 1)});
        FaultFileOps ops(native_file(file, bytes({9})), state);
        auto output = bytes({0xff, 0xff});
        expect_exception<std::out_of_range>([&] { (void)ops.read_exact(near_max, output); });
        REQUIRE(output == bytes({0xff, 0xff}));
        REQUIRE(!state->script_complete());
        check_event(state->trace()[0], 1, FileOp::read, TraceOutcome::script_mismatch, false);
        REQUIRE(!state->trace()[0].eof && !state->trace()[0].transferred);
        REQUIRE(state->trace()[0].error == std::errc::value_too_large);
    }
    {
        TempFile file;
        auto state = plan({fault(1, FileOp::write, FaultEffect::after_prefix, 1)});
        bool attempted = false;
        {
            FaultFileOps ops(std::make_unique<WriteRejectingSpy>(
                native_file(file, bytes({9})), attempted), state);
            expect_exception<std::out_of_range>([&] { ops.write_all(near_max, bytes({1, 2})); });
            REQUIRE(!attempted && !state->script_complete());
            check_event(state->trace()[0], 1, FileOp::write, TraceOutcome::script_mismatch, false);
            REQUIRE(!state->trace()[0].transferred);
        }
        NativeFileOps reopened(DurableFile::open_existing(file.path()));
        REQUIRE(reopened.size() == 1 && read_all(reopened, 1) == bytes({9}));
    }
}

void test_limits() {
    expect_exception<FaultScriptError>([] { (void)plan({}, 0); });
    expect_exception<FaultScriptError>([] { (void)plan({}, FaultScriptState::max_trace + 1); });
    expect_exception<FaultScriptError>([] { (void)plan({fault(0, FileOp::sync, FaultEffect::before)}); });
    expect_exception<FaultScriptError>([] {
        (void)plan({fault(2, FileOp::sync, FaultEffect::before)}, 1);
    });
    expect_exception<FaultScriptError>([] {
        (void)plan({fault(1, FileOp::sync, FaultEffect::before),
                    fault(1, FileOp::size, FaultEffect::before)});
    });
    expect_exception<FaultScriptError>([] {
        (void)plan({fault(2, FileOp::sync, FaultEffect::before),
                    fault(1, FileOp::size, FaultEffect::before)});
    });
    expect_exception<FaultScriptError>([] {
        (void)plan({fault(1, static_cast<FileOp>(999), FaultEffect::before)});
    });
    expect_exception<FaultScriptError>([] {
        (void)plan({fault(1, FileOp::write, static_cast<FaultEffect>(999))});
    });
    expect_exception<FaultScriptError>([] {
        (void)plan({fault(1, FileOp::write, FaultEffect::before, 0, {})});
    });
    expect_exception<FaultScriptError>([] {
        (void)plan({fault(1, FileOp::write, FaultEffect::after_prefix, 0)});
    });
    expect_exception<FaultScriptError>([] {
        (void)plan({fault(1, FileOp::sync, FaultEffect::after_prefix, 1)});
    });
    expect_exception<FaultScriptError>([] {
        (void)plan({fault(1, FileOp::write, FaultEffect::before, 1)});
    });
    expect_exception<FaultScriptError>([] {
        (void)plan({pause(1, {})});
    });
    expect_exception<FaultScriptError>([] {
        auto step = pause(1, std::make_shared<SyncBarrier>(1s));
        step.op = FileOp::write;
        (void)plan({step});
    });
    expect_exception<FaultScriptError>([] {
        auto step = pause(1, std::make_shared<SyncBarrier>(1s));
        step.error = other_error;
        (void)plan({step});
    });
    expect_exception<FaultScriptError>([] {
        auto barrier = std::make_shared<SyncBarrier>(1s);
        (void)plan({pause(1, barrier), pause(2, barrier)});
    });
    expect_exception<FaultScriptError>([] {
        auto step = fault(1, FileOp::sync, FaultEffect::before);
        step.barrier = std::make_shared<SyncBarrier>(1s);
        (void)plan({step});
    });
    expect_exception<FaultScriptError>([] {
        std::vector<FaultStep> steps(FaultScriptState::max_steps + 1);
        (void)FaultScriptState(steps);
    });
    {
        TempFile file;
        auto state = plan({}, 2);
        {
            FaultFileOps ops(native_file(file), state);
            ops.write_all(0, bytes({1}));
            ops.write_all(1, bytes({2}));
            expect_exception<FaultScriptError>([&] { ops.write_all(2, bytes({3})); });
        }
        REQUIRE(state->trace().size() == 2 && state->trace_overflow());
        REQUIRE(!state->script_complete());
        NativeFileOps reopened(DurableFile::open_existing(file.path()));
        REQUIRE(reopened.size() == 2 && read_all(reopened, 2) == bytes({1, 2}));
    }
    {
        TempFile file;
        auto state = plan({fault(2, FileOp::close, FaultEffect::after_full)});
        {
            FaultFileOps ops(native_file(file), state);
            REQUIRE(ops.size() == 0);
        }
        REQUIRE(!state->script_complete()); // Destructor cannot consume programmed close.
        TempFile second;
        expect_exception<FaultScriptError>([&] {
            FaultFileOps ops(native_file(second), state);
        });
    }
    expect_exception<FaultScriptError>([] { FaultFileOps ops({}, plan({})); });
    {
        TempFile file;
        expect_exception<FaultScriptError>([&] { FaultFileOps ops(native_file(file), {}); });
    }
}

void test_barrier() {
    expect_exception<FaultScriptError>([] { (void)SyncBarrier(0ms); });
    expect_exception<FaultScriptError>([] { (void)SyncBarrier(30s + 1ms); });
    for (bool cancel : {false, true}) {
        TempFile file;
        auto barrier = std::make_shared<SyncBarrier>(5s);
        auto state = plan({pause(1, barrier)});
        FaultFileOps ops(native_file(file, bytes({6})), state);
        std::promise<std::error_code> done;
        auto completed = done.get_future();
        std::jthread worker([&] {
            try {
                ops.sync();
                done.set_value(std::error_code{});
            } catch (const std::system_error& error) {
                done.set_value(error.code());
            } catch (...) {
                done.set_exception(std::current_exception());
            }
        });
        // No sleep-based scheduling; the control positively observes arrival.
        const bool arrived = barrier->wait_until_arrived(5s);
        const bool blocked = completed.wait_for(0ms) != std::future_status::ready;
        if (cancel || !arrived || !blocked) barrier->cancel();
        else barrier->release();
        worker.join();
        REQUIRE(arrived && blocked);
        const auto outcome = completed.get();
        if (cancel) {
            REQUIRE(outcome == std::errc::operation_canceled);
            check_event(state->trace()[0], 1, FileOp::sync,
                        TraceOutcome::injected_failure, false);
        } else {
            REQUIRE(!outcome);
            check_event(state->trace()[0], 1, FileOp::sync, TraceOutcome::forwarded, true);
        }
        REQUIRE(state->script_complete());
    }
    {
        TempFile file;
        auto barrier = std::make_shared<SyncBarrier>(10ms);
        auto state = plan({pause(1, barrier)});
        FaultFileOps ops(native_file(file), state);
        expect_system(std::make_error_code(std::errc::timed_out), [&] { ops.sync(); });
        REQUIRE(state->script_complete());
        check_event(state->trace()[0], 1, FileOp::sync, TraceOutcome::injected_failure, false);
        // Control has a terminal timeout; re-using the same object is a script
        // mismatch rather than a second unbounded wait.
        TempFile second;
        auto reused = plan({pause(1, barrier)});
        FaultFileOps other(native_file(second), reused);
        expect_exception<FaultScriptError>([&] { other.sync(); });
        REQUIRE(!reused->script_complete());
        check_event(reused->trace()[0], 1, FileOp::sync, TraceOutcome::script_mismatch, false);
    }
}

} // namespace

int main(int argc, char** argv) {
    try {
        REQUIRE(argc == 2);
        const std::string_view test(argv[1]);
        if (test == "forward") test_forward();
        else if (test == "writes") test_writes();
        else if (test == "reads") test_reads();
        else if (test == "effects") test_effects();
        else if (test == "close") test_close();
        else if (test == "mismatch") test_mismatch();
        else if (test == "limits") test_limits();
        else if (test == "barrier") test_barrier();
        else throw std::runtime_error("unknown fault_file test");
        std::cout << test << ": passed (test seam only; not journal fail-stop proof)\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "fault_file test failed: " << error.what() << '\n';
        return 1;
    }
}
