#pragma once
#include <ledgerforge/bench/workload.hpp>
#include <filesystem>
#include <string>

namespace ledgerforge::bench::runner {
enum class Backend { ledgerforge, sqlite, paired };
struct RunConfig {
    WorkloadConfig workload;
    std::size_t group_size = 1;
    Backend backend = Backend::paired;
    std::filesystem::path output;
    std::string revision; // caller-supplied label, not a verified binary identity
};
// Synthetic synchronous single-caller direct group comparison.
// 0: valid run/parity; 1: failure/unverified; 2: invalid configuration.
[[nodiscard]] int run(const RunConfig& config);
} // namespace ledgerforge::bench::runner
