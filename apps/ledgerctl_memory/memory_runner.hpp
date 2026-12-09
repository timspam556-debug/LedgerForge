#pragma once

#include <ledgerforge/domain/ledger.hpp>

#include <istream>
#include <ostream>

namespace ledgerforge::memory_cli {

// Serial in-memory demo host; its state is scoped to this call. No storage,
// networking or durable guarantees. Each output is a marked memory envelope.
// Returns 0 on clean EOF, nonzero on any incomplete frame, stream failure,
// invalid initialization or unexpected internal exception.
int run_memory(std::istream& input, std::ostream& output, std::ostream& errors,
               domain::Amount supply) noexcept;

} // namespace ledgerforge::memory_cli
