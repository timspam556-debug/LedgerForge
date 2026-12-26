#pragma once

#include <ledgerforge/engine/serial_ledger.hpp>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace ledgerforge::bench::sqlite {
struct Limits {
    domain::Limits domain_limits{};
    std::size_t max_group_jobs = 64;
};
enum class State { ready, poisoned, closed };
struct RuntimeInfo {
    std::string version, source_id, vfs;
    std::vector<std::string> compile_options;
    std::string journal_mode;
    int synchronous = 0, wal_autocheckpoint = 0;
};
struct OpenResult;

// Synthetic benchmark baseline, not a financial service. One owner/caller,
// no direct external SQLite writer or file replacement is supported.
class Baseline final {
public:
    [[nodiscard]] static OpenResult initialize(const std::filesystem::path& directory,
        domain::Amount supply, Limits limits = {});
    [[nodiscard]] static OpenResult open_existing(const std::filesystem::path& directory,
        Limits limits = {});
    ~Baseline() noexcept;
    Baseline(const Baseline&) = delete;
    Baseline& operator=(const Baseline&) = delete;
    Baseline(Baseline&&) = delete;
    Baseline& operator=(Baseline&&) = delete;

    [[nodiscard]] State state() const noexcept { return state_; }
    // One BEGIN IMMEDIATE/COMMIT per ordered bounded group. Responses escape
    // only after COMMIT succeeds under verified WAL/FULL. Failure poisons
    // this instance; no rollback or no-effect inference from an exception.
    [[nodiscard]] std::vector<domain::Decision> submit_batch(std::span<const domain::Mutation> group);
    [[nodiscard]] engine::AccountRead get_account(domain::AccountId account);
    [[nodiscard]] engine::OutcomeRead get_outcome(const domain::RequestId& id);
    [[nodiscard]] domain::LedgerInfo get_status();
    [[nodiscard]] const RuntimeInfo& runtime_info() const;
    // Explicit close outside measured interval. SQLite may checkpoint on
    // last connection close; neither count nor physical flush is inferred.
    void close();
private:
    struct Impl;
    explicit Baseline(std::unique_ptr<Impl> impl) noexcept;
    void require_ready() const;
    std::unique_ptr<Impl> impl_;
    State state_ = State::ready;
};
struct OpenResult {
    std::unique_ptr<Baseline> ledger;
    storage::DirectorySyncResult ledger_directory_sync;
    storage::DirectorySyncResult parent_directory_sync;
};
} // namespace ledgerforge::bench::sqlite
