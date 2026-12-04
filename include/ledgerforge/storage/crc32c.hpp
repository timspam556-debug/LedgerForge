#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

namespace ledgerforge::storage {

// CRC-32C (Castagnoli), reflected, initial and final XOR all ones.
// This checksum detects accidental corruption, not malicious tampering.
[[nodiscard]] std::uint32_t crc32c(std::span<const std::byte> bytes) noexcept;

}  // namespace ledgerforge::storage
