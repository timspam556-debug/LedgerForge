#pragma once

#include <ledgerforge/transport/command_codec.hpp>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <iosfwd>
#include <optional>
#include <string>
#include <unordered_set>
#include <vector>

namespace ledgerforge::bench {
inline constexpr std::size_t max_attempts = 1'000'000;
inline constexpr std::uint32_t trace_version = 1;

enum class Phase { setup, warmup, timed };
enum class Intent {
    setup_create, setup_fund, transfer_candidate, reject_missing, reject_insufficient,
    repeat, conflict, read_account, read_outcome, read_status,
    sticky_reject, sticky_fund, sticky_repeat
};
enum class Operation { create_account, transfer, get_account, get_outcome, get_status };
enum class Dependency { terminal, applied }; // required predecessor result

struct WorkloadConfig {
    std::uint64_t seed = 0;
    std::size_t accounts = 100;
    domain::Amount initial_balance = 1000;
    std::size_t warmup_attempts = 100;
    std::size_t timed_attempts = 1000;
    unsigned hotspot_percent = 80;
    bool operator==(const WorkloadConfig&) const = default;
};
struct Predecessor {
    std::size_t index;
    Dependency required;
    bool operator==(const Predecessor&) const = default;
};
struct TraceItem {
    std::size_t index;
    Phase phase;
    Intent intent;
    transport::Command command;
    std::optional<Predecessor> predecessor;
    bool operator==(const TraceItem&) const = default;
};
struct Workload {
    WorkloadConfig config;
    domain::Amount supply;
    std::vector<TraceItem> items;
};

// Finish setup before warmup, warmup before measurement. A dependent command
// must wait for actual predecessor terminal completion (APPLIED where marked).
// A failed prerequisite is an explicitly counted blocked timed attempt, not a
// fabricated mutation. Parallel unconstrained transfer outcomes can differ.
[[nodiscard]] Workload generate(const WorkloadConfig& config);
[[nodiscard]] Operation operation_of(const transport::Command& command) noexcept;
// Stable v1 canonical synthetic CSV; FNV-1a64 is a reproducibility identity,
// not a security checksum. Includes config, phase, command and dependency.
void write_trace_csv(std::ostream& out, const Workload& workload);
[[nodiscard]] std::uint64_t trace_fingerprint(const Workload& workload);

enum class Disposition { response, ambiguous, cancelled_no_effect, blocked_dependency };
struct Sample {
    std::size_t index;
    Operation operation;
    Disposition disposition;
    std::optional<domain::Status> status;
    // commit_seq (including conflict original seq) for mutation, observed_seq
    // for a read. Transients and nonresponses have no sequence.
    std::optional<domain::CommitSeq> sequence;
    bool replayed;
    std::chrono::nanoseconds elapsed;
    bool operator==(const Sample&) const = default;
};

struct Distribution {
    std::optional<std::uint64_t> p50_ns, p95_ns, p99_ns;
    bool operator==(const Distribution&) const = default;
};
struct Summary {
    std::size_t attempts = 0, responses = 0, fresh_terminal = 0;
    std::size_t fresh_applied_transfer = 0, fresh_applied_create = 0, fresh_rejected = 0;
    std::size_t replayed_terminal = 0, replayed_rejected = 0, conflicts = 0;
    std::size_t read_ok = 0, read_missing = 0, transient = 0;
    std::size_t ambiguous = 0, cancelled_no_effect = 0, blocked_dependency = 0;
    Distribution latency;
};

[[nodiscard]] std::chrono::nanoseconds elapsed_ns(std::chrono::steady_clock::time_point start,
                                                 std::chrono::steady_clock::time_point end);

// Thread-local usage only. Join workers before merge. No silent sample loss:
// full cap, duplicate index or invalid result is an error. Verify complete
// timed coverage before publishing metrics. No throughput from latency sum.
class LatencyCollector {
public:
    explicit LatencyCollector(std::size_t capacity);
    LatencyCollector(const LatencyCollector&) = delete;
    LatencyCollector& operator=(const LatencyCollector&) = delete;
    LatencyCollector(LatencyCollector&&) = delete;
    LatencyCollector& operator=(LatencyCollector&&) = delete;
    void record(Sample sample);
    void merge(const LatencyCollector& joined);
    [[nodiscard]] const std::vector<Sample>& samples() const noexcept { return samples_; }
    // Partial/thread-local diagnostics only: use summarize_complete for a
    // publishable measurement against the exact generated trace.
    [[nodiscard]] Summary summarize() const;
    [[nodiscard]] Summary summarize_complete(const Workload& workload) const;
    void require_complete(const Workload& workload) const;
private:
    std::size_t capacity_;
    std::vector<Sample> samples_;
    std::unordered_set<std::size_t> indices_;
};

// Caller-supplied actual environment and durability policy; unknown fields
// can be null. No fabricated performance measurements or assumed parity.
struct RunMetadata {
    std::string backend, backend_version, durability_policy, source_revision;
    std::optional<std::string> hardware, os, compiler, filesystem;
    std::size_t batch_size = 1, producers = 1;
};
void write_samples_csv(std::ostream& out, const Workload& workload,
                       const LatencyCollector& results);
void write_metadata_json(std::ostream& out, const Workload& workload,
                         const RunMetadata& metadata);

} // namespace ledgerforge::bench
