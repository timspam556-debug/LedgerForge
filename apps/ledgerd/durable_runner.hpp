#pragma once

#include <ledgerforge/engine/serial_ledger.hpp>
#include <iosfwd>

namespace ledgerforge::durable_cli {

// The caller owns a real ready ledger and must close it on every exit.
// A failed return never implies rollback of a previously submitted request.
[[nodiscard]] int run_durable(std::istream& input, std::ostream& output,
                              std::ostream& errors, engine::SerialLedger& ledger) noexcept;

} // namespace ledgerforge::durable_cli
