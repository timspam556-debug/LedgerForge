#pragma once

#include "ledgerforge/storage/file_ops.hpp"

#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stdexcept>
#include <system_error>
#include <vector>

namespace ledgerforge::test_support {

// A finite, single-use sync pause. Only its controller methods are
// thread-safe. The FileOps caller waits until release/cancel/timeout;
// no detached worker is created. The shared_ptr in FaultStep keeps this
// control alive for the entire call.
class SyncBarrier final {
public:
    explicit SyncBarrier(std::chrono::milliseconds timeout);
    SyncBarrier(const SyncBarrier&) = delete;
    SyncBarrier& operator=(const SyncBarrier&) = delete;

    [[nodiscard]] bool wait_until_arrived(std::chrono::milliseconds max_wait);
    void release();
    void cancel();

private:
    friend class FaultFileOps;
    enum class Result { pending, released, cancelled, timed_out, reused };
    [[nodiscard]] Result arrive_and_wait();

    std::chrono::milliseconds timeout_;
    std::mutex mutex_;
    std::condition_variable cv_;
    bool arrived_ = false;
    Result result_ = Result::pending;
};

enum class FileOp { read, write, size, truncate, sync, close };
enum class FaultEffect { before, after_prefix, after_full, pause_before_sync };

struct FaultStep {
    // Strictly increasing global call ordinal, starting at 1. Gaps forward
    // normally. A different operation at this ordinal is a script error.
    std::size_t ordinal{};
    FileOp op{};
    FaultEffect effect{};
    // Only after_prefix uses this field. At dispatch it must satisfy
    // 0 < prefix_bytes < the actual request size, and the original full
    // offset/length must fit the native signed-64-bit byte range.
    std::size_t prefix_bytes{};
    std::error_code error{std::make_error_code(std::errc::io_error)};
    // Only pause_before_sync uses this; its programmed error must be empty.
    std::shared_ptr<SyncBarrier> barrier{};
};

enum class TraceOutcome {
    pending,
    forwarded,
    injected_failure,
    script_mismatch,
    delegate_failure,
    native_short_read
};

struct FaultTraceEvent {
    std::size_t ordinal{};
    FileOp op{};
    // For truncate, offset holds the requested new file size. For
    // size/sync/close these fields are absent. No byte payload is stored.
    std::optional<std::uint64_t> offset{};
    std::optional<std::size_t> count{};
    std::optional<FaultEffect> scripted_effect{};
    TraceOutcome outcome{TraceOutcome::pending};
    bool delegate_completed{};
    // A native exception leaves effects unknown, never guessed.
    std::optional<std::size_t> transferred{};
    std::optional<bool> eof{};
    std::optional<std::uint64_t> size_result{};
    std::optional<std::error_code> error{};
};

class FaultScriptError : public std::logic_error {
public:
    using std::logic_error::logic_error;
};

// External, bounded script/trace owner survives the adapter and its
// delegate. Inspect only once the single FileOps caller is quiescent.
// A state may be attached to exactly one adapter for its lifetime.
class FaultScriptState final {
public:
    static constexpr std::size_t max_steps = 256;
    static constexpr std::size_t max_trace = 4096;

    explicit FaultScriptState(std::span<const FaultStep> script,
                              std::size_t trace_limit = 512);
    FaultScriptState(const FaultScriptState&) = delete;
    FaultScriptState& operator=(const FaultScriptState&) = delete;

    [[nodiscard]] std::span<const FaultTraceEvent> trace() const noexcept {
        return trace_;
    }
    // Complete requires every scheduled step to reach its programmed
    // effect. Native failure/short EOF on a programmed step is unsatisfied,
    // with its actual result preserved in the trace and caller contract.
    [[nodiscard]] bool script_complete() const noexcept {
        return next_step_ == script_.size() && !script_failed_ && !script_unsatisfied_ && !trace_overflow_;
    }
    [[nodiscard]] bool trace_overflow() const noexcept { return trace_overflow_; }

private:
    friend class FaultFileOps;
    std::vector<FaultStep> script_;
    std::vector<FaultTraceEvent> trace_;
    std::size_t trace_limit_;
    std::size_t next_step_ = 0;
    bool claimed_ = false;
    bool script_failed_ = false;
    bool script_unsatisfied_ = false;
    bool trace_overflow_ = false;
};

// Test-only fault seam; never compiled into a production library.
// Owns an actual FileOps implementation, normally NativeFileOps on a
// temporary file. Calls preserve native errors and only actual read EOF.
class FaultFileOps final : public storage::FileOps {
public:
    FaultFileOps(std::unique_ptr<storage::FileOps> delegate,
                 std::shared_ptr<FaultScriptState> state);
    ~FaultFileOps() noexcept override = default;
    FaultFileOps(const FaultFileOps&) = delete;
    FaultFileOps& operator=(const FaultFileOps&) = delete;
    FaultFileOps(FaultFileOps&&) = delete;
    FaultFileOps& operator=(FaultFileOps&&) = delete;

    [[nodiscard]] storage::ReadResult read_exact(std::uint64_t offset,
                                                 std::span<std::byte> bytes) override;
    void write_all(std::uint64_t offset, std::span<const std::byte> bytes) override;
    [[nodiscard]] std::uint64_t size() const override;
    void truncate(std::uint64_t new_size) override;
    void sync() override;
    void close() override;

private:
    struct Call {
        FaultTraceEvent& event;
        const FaultStep* step;
    };

    [[nodiscard]] Call begin(FileOp op,
                             std::optional<std::uint64_t> offset = std::nullopt,
                             std::optional<std::size_t> count = std::nullopt) const;
    void before(Call call) const;
    void after(Call call) const;
    [[noreturn]] void mismatch(FaultTraceEvent& event, const char* message) const;
    [[noreturn]] static void inject(FaultTraceEvent& event, std::error_code error);

    std::unique_ptr<storage::FileOps> delegate_;
    std::shared_ptr<FaultScriptState> state_;
};

} // namespace ledgerforge::test_support
