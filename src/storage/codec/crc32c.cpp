#include "ledgerforge/storage/crc32c.hpp"

namespace ledgerforge::storage {

std::uint32_t crc32c(std::span<const std::byte> bytes) noexcept {
    constexpr std::uint32_t polynomial = 0x82f63b78u;
    std::uint32_t crc = 0xffffffffu;
    for (const auto byte : bytes) {
        crc ^= std::to_integer<std::uint32_t>(byte);
        for (int bit = 0; bit < 8; ++bit) {
            const std::uint32_t mask = 0u - (crc & 1u);
            crc = (crc >> 1u) ^ (polynomial & mask);
        }
    }
    return crc ^ 0xffffffffu;
}

}  // namespace ledgerforge::storage
