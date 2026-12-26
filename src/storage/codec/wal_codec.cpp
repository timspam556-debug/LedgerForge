#include "ledgerforge/storage/wal_codec.hpp"

#include "ledgerforge/storage/crc32c.hpp"

#include <algorithm>
#include <array>
#include <type_traits>

namespace ledgerforge::storage {
namespace {

using Bytes = std::span<const std::byte>;
using MutBytes = std::span<std::byte>;

constexpr std::array<std::byte, 4> magic{
    std::byte{0x4c}, std::byte{0x46}, std::byte{0x57}, std::byte{0x31}};
constexpr std::array<std::byte, 4> end_marker{
    std::byte{0x45}, std::byte{0x4e}, std::byte{0x44}, std::byte{0x31}};
constexpr std::uint16_t format_version = 1;

template <class T>
T read_le(Bytes bytes, std::size_t offset) noexcept {
    static_assert(std::is_unsigned_v<T>);
    std::uint64_t result = 0;
    for (std::size_t i = 0; i < sizeof(T); ++i) {
        result |= std::to_integer<std::uint64_t>(bytes[offset + i]) << (8u * i);
    }
    return static_cast<T>(result);
}

template <class T>
void write_le(MutBytes bytes, std::size_t offset, T value) noexcept {
    static_assert(std::is_unsigned_v<T>);
    for (std::size_t i = 0; i < sizeof(T); ++i) {
        bytes[offset + i] = std::byte{static_cast<unsigned char>(
            static_cast<std::uint64_t>(value) >> (8u * i))};
    }
}

[[nodiscard]] constexpr std::size_t payload_size(WalRecordType type) noexcept {
    switch (type) {
        case WalRecordType::genesis: return 8;
        case WalRecordType::create: return 28;
        case WalRecordType::transfer: return 44;
    }
    return 0;
}

[[nodiscard]] constexpr bool is_valid_sequence(WalRecordType type,
                                                std::uint64_t sequence) noexcept {
    return sequence <= wal_max_value &&
           ((sequence == 0) == (type == WalRecordType::genesis));
}

[[nodiscard]] bool is_nonzero_id(const WalRequestId& id) noexcept {
    return std::any_of(id.begin(), id.end(),
                       [](std::byte byte) { return byte != std::byte{0}; });
}

[[nodiscard]] constexpr bool is_valid_outcome(WalRecordType type,
                                               WalOutcome outcome) noexcept {
    switch (type) {
        case WalRecordType::create:
            return outcome == WalOutcome::applied ||
                   outcome == WalOutcome::account_exists;
        case WalRecordType::transfer:
            return outcome == WalOutcome::applied ||
                   outcome == WalOutcome::account_not_found ||
                   outcome == WalOutcome::insufficient_funds ||
                   outcome == WalOutcome::balance_overflow;
        case WalRecordType::genesis:
            return false;
    }
    return false;
}

[[nodiscard]] WalRecordType record_type(const WalRecord& record) noexcept {
    if (std::holds_alternative<WalGenesis>(record.payload)) {
        return WalRecordType::genesis;
    }
    if (std::holds_alternative<WalCreate>(record.payload)) {
        return WalRecordType::create;
    }
    return WalRecordType::transfer;
}

[[nodiscard]] WalCodecError validate_record(const WalRecord& record) noexcept {
    const auto type = record_type(record);
    if (!is_valid_sequence(type, record.sequence)) {
        return WalCodecError::invalid_sequence;
    }
    return std::visit([type](const auto& payload) {
        using T = std::decay_t<decltype(payload)>;
        if constexpr (std::is_same_v<T, WalGenesis>) {
            if (payload.supply == 0 || payload.supply > wal_max_value) {
                return WalCodecError::invalid_payload;
            }
        } else {
            if (!is_valid_outcome(type, payload.outcome)) {
                return WalCodecError::invalid_outcome;
            }
            if (!is_nonzero_id(payload.request_id)) {
                return WalCodecError::invalid_payload;
            }
            if constexpr (std::is_same_v<T, WalCreate>) {
                if (payload.account_id == 0 || payload.account_id > wal_max_value) {
                    return WalCodecError::invalid_payload;
                }
            } else {
                if (payload.from > wal_max_value || payload.to > wal_max_value ||
                    payload.from == payload.to || payload.amount == 0 ||
                    payload.amount > wal_max_value) {
                    return WalCodecError::invalid_payload;
                }
            }
        }
        return WalCodecError::none;
    }, record.payload);
}

[[nodiscard]] DecodeWalResult corrupt(WalCodecError error) noexcept {
    return {DecodeWalStatus::corrupt, error, std::nullopt, 0};
}
[[nodiscard]] DecodeWalResult incomplete() noexcept {
    return {DecodeWalStatus::incomplete, WalCodecError::short_input, std::nullopt, 0};
}

}  // namespace

EncodeWalResult encode_wal_frame(const WalRecord& record) noexcept {
    EncodeWalResult result;
    result.error = validate_record(record);
    if (!result.ok()) {
        return result;
    }

    const auto type = record_type(record);
    const auto length = payload_size(type);
    const std::size_t checksum_offset = wal_header_size + length;
    result.frame.size = checksum_offset + wal_trailer_size;
    MutBytes bytes{result.frame.bytes};

    std::copy(magic.begin(), magic.end(), bytes.begin());
    write_le(bytes, 4, format_version);
    write_le(bytes, 6, static_cast<std::uint16_t>(type));
    write_le(bytes, 8, static_cast<std::uint32_t>(length));
    write_le(bytes, 12, record.sequence);
    write_le(bytes, 20, crc32c(bytes.first(20)));

    auto payload = bytes.subspan(wal_header_size, length);
    std::visit([payload](const auto& record_payload) {
        using T = std::decay_t<decltype(record_payload)>;
        if constexpr (std::is_same_v<T, WalGenesis>) {
            write_le(payload, 0, record_payload.supply);
        } else {
            std::copy(record_payload.request_id.begin(),
                      record_payload.request_id.end(), payload.begin());
            write_le(payload, 16, static_cast<std::uint16_t>(record_payload.outcome));
            write_le(payload, 18, std::uint16_t{0});  // reserved
            if constexpr (std::is_same_v<T, WalCreate>) {
                write_le(payload, 20, record_payload.account_id);
            } else {
                write_le(payload, 20, record_payload.from);
                write_le(payload, 28, record_payload.to);
                write_le(payload, 36, record_payload.amount);
            }
        }
    }, record.payload);

    write_le(bytes, checksum_offset, crc32c(bytes.first(checksum_offset)));
    auto trailer = bytes.subspan(checksum_offset + 4, end_marker.size());
    std::copy(end_marker.begin(), end_marker.end(), trailer.begin());
    return result;
}

DecodeWalResult decode_wal_frame(
    Bytes input, std::optional<std::uint64_t> expected_sequence) noexcept {
    // Short prefixes must still agree with every fully available header field.
    const std::size_t magic_count = std::min(input.size(), magic.size());
    if (!std::equal(magic.begin(), magic.begin() + magic_count, input.begin())) {
        return corrupt(WalCodecError::invalid_magic);
    }
    if (input.size() < 6) {
        return incomplete();
    }
    if (read_le<std::uint16_t>(input, 4) != format_version) {
        return corrupt(WalCodecError::unsupported_version);
    }
    if (input.size() < 8) {
        return incomplete();
    }
    const auto type = static_cast<WalRecordType>(read_le<std::uint16_t>(input, 6));
    const auto length = payload_size(type);
    if (length == 0) {
        return corrupt(WalCodecError::unknown_type);
    }
    if (input.size() < 12) {
        return incomplete();
    }
    if (read_le<std::uint32_t>(input, 8) != length) {
        return corrupt(WalCodecError::invalid_length);
    }
    if (input.size() < 20) {
        return incomplete();
    }
    const auto seq = read_le<std::uint64_t>(input, 12);
    if (!is_valid_sequence(type, seq)) {
        return corrupt(WalCodecError::invalid_sequence);
    }
    if (expected_sequence && seq != *expected_sequence) {
        return corrupt(WalCodecError::sequence_mismatch);
    }
    if (input.size() < wal_header_size) {
        return incomplete();
    }
    if (read_le<std::uint32_t>(input, 20) != crc32c(input.first(20))) {
        return corrupt(WalCodecError::invalid_header_crc);
    }
    // Never use arbitrary on-disk length values for allocation or arithmetic.
    // length came from the fixed type schema, not the input length field.
    const std::size_t checksum_offset = wal_header_size + length;
    const std::size_t frame_size = checksum_offset + wal_trailer_size;
    if (input.size() < frame_size) {
        return incomplete();
    }
    if (read_le<std::uint32_t>(input, checksum_offset) !=
        crc32c(input.first(checksum_offset))) {
        return corrupt(WalCodecError::invalid_frame_crc);
    }
    auto trailer = input.subspan(checksum_offset + 4, end_marker.size());
    if (!std::equal(trailer.begin(), trailer.end(), end_marker.begin())) {
        return corrupt(WalCodecError::invalid_trailer);
    }

    const auto payload = input.subspan(wal_header_size, length);
    WalRecord record;
    record.sequence = seq;
    if (type == WalRecordType::genesis) {
        record.payload = WalGenesis{read_le<std::uint64_t>(payload, 0)};
    } else {
        const auto reserved = read_le<std::uint16_t>(payload, 18);
        if (reserved != 0) {
            return corrupt(WalCodecError::invalid_reserved);
        }
        WalRequestId id{};
        std::copy_n(payload.begin(), id.size(), id.begin());
        const auto outcome = static_cast<WalOutcome>(read_le<std::uint16_t>(payload, 16));
        const auto first = read_le<std::uint64_t>(payload, 20);
        if (type == WalRecordType::create) {
            record.payload = WalCreate{id, outcome, first};
        } else {
            record.payload = WalTransfer{
                id, outcome, first, read_le<std::uint64_t>(payload, 28),
                read_le<std::uint64_t>(payload, 36)};
        }
    }
    const auto error = validate_record(record);
    if (error != WalCodecError::none) {
        return corrupt(error);
    }
    return {DecodeWalStatus::complete, WalCodecError::none, record, frame_size};
}

}  // namespace ledgerforge::storage
