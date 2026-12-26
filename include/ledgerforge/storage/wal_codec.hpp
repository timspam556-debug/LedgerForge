#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <variant>

namespace ledgerforge::storage {

// These are storage-only DTOs for the v1 byte format. Domain mapping and
// replay decisions belong to recovery, not this stateless codec.
inline constexpr std::size_t wal_header_size = 24;
inline constexpr std::size_t wal_trailer_size = 8;
inline constexpr std::size_t wal_max_frame_size = 256;
inline constexpr std::uint64_t wal_max_value = 0x7fff'ffff'ffff'ffffULL;
using WalRequestId = std::array<std::byte, 16>;

enum class WalRecordType : std::uint16_t {
    genesis = 1,
    create = 2,
    transfer = 3,
};

enum class WalOutcome : std::uint16_t {
    applied = 0,
    account_exists = 1,
    account_not_found = 2,
    insufficient_funds = 3,
    balance_overflow = 4,
};

struct WalGenesis {
    std::uint64_t supply{};
    bool operator==(const WalGenesis&) const = default;
};

struct WalCreate {
    WalRequestId request_id{};
    WalOutcome outcome{};
    std::uint64_t account_id{};
    bool operator==(const WalCreate&) const = default;
};

struct WalTransfer {
    WalRequestId request_id{};
    WalOutcome outcome{};
    std::uint64_t from{};
    std::uint64_t to{};
    std::uint64_t amount{};
    bool operator==(const WalTransfer&) const = default;
};

using WalPayload = std::variant<WalGenesis, WalCreate, WalTransfer>;
struct WalRecord {
    std::uint64_t sequence{};
    WalPayload payload{};
    bool operator==(const WalRecord&) const = default;
};

enum class WalCodecError {
    none,
    short_input,
    invalid_magic,
    unsupported_version,
    unknown_type,
    invalid_length,
    invalid_sequence,
    sequence_mismatch,
    invalid_header_crc,
    invalid_frame_crc,
    invalid_trailer,
    invalid_reserved,
    invalid_outcome,
    invalid_payload,
};

struct EncodedWalFrame {
    std::array<std::byte, wal_max_frame_size> bytes{};
    std::size_t size{};
    [[nodiscard]] std::span<const std::byte> view() const noexcept {
        return {bytes.data(), size};
    }
};

struct EncodeWalResult {
    EncodedWalFrame frame{};
    WalCodecError error{WalCodecError::none};
    [[nodiscard]] bool ok() const noexcept { return error == WalCodecError::none; }
};

enum class DecodeWalStatus {
    complete,
    incomplete,
    corrupt,
};

struct DecodeWalResult {
    DecodeWalStatus status{DecodeWalStatus::incomplete};
    WalCodecError error{WalCodecError::short_input};
    std::optional<WalRecord> record{};
    // Only a complete record consumes bytes. Trailing input is not consumed.
    std::size_t consumed{};
};

// Encoding rejects noncanonical records, including impossible type/sequence
// combinations. No native structs or platform endianness are serialized.
[[nodiscard]] EncodeWalResult encode_wal_frame(const WalRecord& record) noexcept;

// Inspect only the first frame; extra bytes belong to the next frame.
// Incomplete means the available physical prefix is consistent with the header
// contract but lacks bytes to finish the frame. Callers must establish physical
// EOF themselves; incomplete must never hide an actual I/O error. An expected
// sequence is optional, but the scanner should pass it to reject partial headers
// with an already-complete, wrong sequence. Only recovery validates prior state,
// business decisions, duplicate IDs, required genesis, and file-level limits.
[[nodiscard]] DecodeWalResult decode_wal_frame(
    std::span<const std::byte> input,
    std::optional<std::uint64_t> expected_sequence = std::nullopt) noexcept;

}  // namespace ledgerforge::storage
