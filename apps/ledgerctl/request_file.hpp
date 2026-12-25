#pragma once

#include <ledgerforge/domain/ledger.hpp>
#include <ledgerforge/storage/durable_file.hpp>

#include <filesystem>
#include <string>

namespace ledgerforge::client {

struct RetainedRequest {
    domain::Mutation mutation;
    std::string line; // Exact canonical JSON and one LF.
};

// OS entropy, bounded nonzero attempts. Failure requires an explicit ID; no
// time-based fallback or claim of guaranteed uniqueness.
[[nodiscard]] domain::RequestId generate_request_id();

// This format is deliberately fixed and compact: all user fields are
// validated canonical decimal/hex values, not arbitrary JSON strings.
[[nodiscard]] std::string canonical_line(const domain::Mutation& mutation);
[[nodiscard]] std::string outcome_line(const domain::RequestId& id);

// Never overwrite/recreate. File sync and existing-parent directory barrier
// before reporting success. On interrupted save an invalid partial file may
// remain; never send it or silently generate a different logical ID.
[[nodiscard]] storage::DirectorySyncResult save_request(
    const std::filesystem::path& path, const domain::Mutation& mutation);

// Native regular-file read, exact bounded size/EOF, single canonical
// mutation + LF. Reaffirm file+parent sync before emitting or dispatching.
// The caller must not edit the file concurrently or between attempts.
[[nodiscard]] RetainedRequest load_request(const std::filesystem::path& path,
    storage::DirectorySyncResult& directory_sync);

} // namespace ledgerforge::client
