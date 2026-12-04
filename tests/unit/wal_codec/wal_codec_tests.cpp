#include "ledgerforge/storage/crc32c.hpp"
#include "ledgerforge/storage/wal_codec.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <iostream>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {
using namespace ledgerforge::storage;
using Bytes = std::vector<std::byte>;

void require(bool condition, const char* expression, int line) {
    if (!condition) {
        throw std::runtime_error(std::string{"line "} + std::to_string(line) +
                                 ": " + expression);
    }
}
#define REQUIRE(expr) require(static_cast<bool>(expr), #expr, __LINE__)

unsigned hex_digit(char c) {
    if (c >= '0' && c <= '9') {
        return static_cast<unsigned>(c - '0');
    }
    if (c >= 'a' && c <= 'f') {
        return static_cast<unsigned>(c - 'a') + 10u;
    }
    throw std::runtime_error("invalid fixture hexadecimal digit");
}
Bytes bytes_from_hex(std::string_view text) {
    REQUIRE(text.size() % 2 == 0);
    Bytes bytes;
    for (std::size_t i = 0; i < text.size(); i += 2) {
        bytes.push_back(std::byte{static_cast<unsigned char>(
            hex_digit(text[i]) * 16u + hex_digit(text[i + 1]))});
    }
    return bytes;
}
WalRequestId id_from_hex(std::string_view text) {
    auto bytes = bytes_from_hex(text);
    WalRequestId id{};
    REQUIRE(bytes.size() == id.size());
    std::copy(bytes.begin(), bytes.end(), id.begin());
    return id;
}

const auto create_id = id_from_hex("b7bb76e7b937cf4d8c2f47fe018a6c45");
const auto transfer_id = id_from_hex("c64bd74b70f4437f946c2aefe7fee8e1");

struct Golden {
    WalRecord record;
    std::string_view hex;
};

// Independently derived v1 fixtures: Python struct.pack little-endian fields
// and table-driven Castagnoli CRC (the implementation under test is bitwise).
const std::array<Golden, 4> goldens{{
    {{0, WalGenesis{1000000}},
     "4c46573101000100080000000000000000000000bb40a82340420f000000000037c49e7d454e4431"},
    {{1, WalCreate{create_id, WalOutcome::applied, 42}},
     "4c465731010002001c0000000100000000000000854a734ab7bb76e7b937cf4d8c2"
     "f47fe018a6c45000000002a00000000000000b426398c454e4431"},
    {{2, WalTransfer{transfer_id, WalOutcome::applied, 0, 42, 12000}},
     "4c465731010003002c00000002000000000000009ff04aeec64bd74b70f4437f94"
     "6c2aefe7fee8e10000000000000000000000002a00000000000000e02e000000000000dfc39b11454e4431"},
    {{3, WalTransfer{transfer_id, WalOutcome::insufficient_funds, 42, 0, 12000}},
     "4c465731010003002c0000000300000000000000b88d76a7c64bd74b70f4437f94"
     "6c2aefe7fee8e1030000002a000000000000000000000000000000e02e000000000000890ffe09454e4431"},
}};

void require_complete(const DecodeWalResult& result,
                      const WalRecord& record, std::size_t size) {
    REQUIRE(result.status == DecodeWalStatus::complete);
    REQUIRE(result.error == WalCodecError::none);
    REQUIRE(result.record.has_value());
    REQUIRE(*result.record == record);
    REQUIRE(result.consumed == size);
}
void require_incomplete(const DecodeWalResult& result) {
    REQUIRE(result.status == DecodeWalStatus::incomplete);
    REQUIRE(result.error == WalCodecError::short_input);
    REQUIRE(!result.record.has_value());
    REQUIRE(result.consumed == 0);
}
void require_corrupt(const DecodeWalResult& result, WalCodecError expected) {
    REQUIRE(result.status == DecodeWalStatus::corrupt);
    REQUIRE(result.error == expected);
    REQUIRE(!result.record.has_value());
    REQUIRE(result.consumed == 0);
}
void require_encode_error(const WalRecord& record, WalCodecError expected) {
    auto encoded = encode_wal_frame(record);
    REQUIRE(!encoded.ok());
    REQUIRE(encoded.error == expected);
    REQUIRE(encoded.frame.size == 0);
}

void write_u32(Bytes& bytes, std::size_t offset, std::uint32_t value) {
    for (unsigned i = 0; i < 4; ++i) {
        bytes.at(offset + i) = std::byte{static_cast<unsigned char>(value >> (8u * i))};
    }
}
void repair_payload_crc(Bytes& bytes) {
    const auto offset = bytes.size() - wal_trailer_size;
    write_u32(bytes, offset, crc32c(std::span<const std::byte>{bytes}.first(offset)));
}

void test_crc() {
    REQUIRE(crc32c({}) == 0);
    constexpr std::string_view text{"123456789"};
    REQUIRE(crc32c(std::as_bytes(std::span{text.data(), text.size()})) == 0xe3069283u);
    std::array<std::byte, 32> zero{};
    REQUIRE(crc32c(zero) == 0x8a9136aau);
}

void test_goldens() {
    for (const auto& fixture : goldens) {
        const auto expected = bytes_from_hex(fixture.hex);
        const auto result = encode_wal_frame(fixture.record);
        REQUIRE(result.ok());
        REQUIRE(result.frame.size == expected.size());
        REQUIRE(std::equal(result.frame.view().begin(), result.frame.view().end(),
                           expected.begin(), expected.end()));
        require_complete(decode_wal_frame(expected, fixture.record.sequence),
                         fixture.record, expected.size());
    }
}

void test_prefixes() {
    for (const auto& fixture : goldens) {
        const auto bytes = bytes_from_hex(fixture.hex);
        for (std::size_t n = 0; n < bytes.size(); ++n) {
            require_incomplete(decode_wal_frame(
                std::span<const std::byte>{bytes}.first(n), fixture.record.sequence));
        }
    }

    auto bytes = bytes_from_hex(goldens[1].hex);
    bytes[0] = std::byte{0};
    require_corrupt(decode_wal_frame(std::span<const std::byte>{bytes}.first(1)),
                    WalCodecError::invalid_magic);
    bytes = bytes_from_hex(goldens[1].hex);
    bytes[4] = std::byte{2};
    require_corrupt(decode_wal_frame(std::span<const std::byte>{bytes}.first(6)),
                    WalCodecError::unsupported_version);
    bytes = bytes_from_hex(goldens[1].hex);
    bytes[6] = std::byte{0x7f};
    require_corrupt(decode_wal_frame(std::span<const std::byte>{bytes}.first(8)),
                    WalCodecError::unknown_type);
    bytes = bytes_from_hex(goldens[1].hex);
    bytes[8] = std::byte{0xff};
    bytes[9] = std::byte{0xff};
    bytes[10] = std::byte{0xff};
    bytes[11] = std::byte{0xff};
    require_corrupt(decode_wal_frame(std::span<const std::byte>{bytes}.first(12)),
                    WalCodecError::invalid_length);
    bytes = bytes_from_hex(goldens[1].hex);
    bytes[19] = std::byte{0x80};
    require_corrupt(decode_wal_frame(std::span<const std::byte>{bytes}.first(20)),
                    WalCodecError::invalid_sequence);
    bytes = bytes_from_hex(goldens[1].hex);
    require_corrupt(decode_wal_frame(std::span<const std::byte>{bytes}.first(20), 2),
                    WalCodecError::sequence_mismatch);
    bytes[20] ^= std::byte{1};
    require_corrupt(decode_wal_frame(std::span<const std::byte>{bytes}.first(24)),
                    WalCodecError::invalid_header_crc);
}

void test_corruption() {
    // Every single-bit mutation of every complete golden frame must fail closed.
    for (const auto& fixture : goldens) {
        const auto bytes = bytes_from_hex(fixture.hex);
        for (std::size_t i = 0; i < bytes.size(); ++i) {
            for (unsigned bit = 0; bit < 8; ++bit) {
                auto damaged = bytes;
                damaged[i] ^= std::byte{static_cast<unsigned char>(1u << bit)};
                const auto result = decode_wal_frame(damaged);
                REQUIRE(result.status == DecodeWalStatus::corrupt);
                REQUIRE(result.error != WalCodecError::none);
                REQUIRE(!result.record.has_value());
                REQUIRE(result.consumed == 0);
            }
        }
    }

    auto bytes = bytes_from_hex(goldens[2].hex);
    bytes[24] ^= std::byte{1};
    require_corrupt(decode_wal_frame(bytes), WalCodecError::invalid_frame_crc);
    bytes = bytes_from_hex(goldens[2].hex);
    bytes.back() ^= std::byte{1};
    require_corrupt(decode_wal_frame(bytes), WalCodecError::invalid_trailer);
    bytes = bytes_from_hex(goldens[2].hex);
    require_corrupt(decode_wal_frame(bytes, 3), WalCodecError::sequence_mismatch);
}

void test_semantic() {
    // A valid checksum doesn't make malformed fields canonical.
    auto bytes = bytes_from_hex(goldens[0].hex);
    std::fill_n(bytes.begin() + 24, 8, std::byte{0});
    repair_payload_crc(bytes);
    require_corrupt(decode_wal_frame(bytes), WalCodecError::invalid_payload);

    bytes = bytes_from_hex(goldens[1].hex);
    bytes[42] = std::byte{1};  // nonzero reserved
    repair_payload_crc(bytes);
    require_corrupt(decode_wal_frame(bytes), WalCodecError::invalid_reserved);

    bytes = bytes_from_hex(goldens[1].hex);
    bytes[40] = std::byte{2};  // ACCOUNT_NOT_FOUND incompatible with CREATE
    repair_payload_crc(bytes);
    require_corrupt(decode_wal_frame(bytes), WalCodecError::invalid_outcome);

    bytes = bytes_from_hex(goldens[1].hex);
    std::fill_n(bytes.begin() + 24, 16, std::byte{0});
    repair_payload_crc(bytes);
    require_corrupt(decode_wal_frame(bytes), WalCodecError::invalid_payload);

    bytes = bytes_from_hex(goldens[1].hex);
    std::fill_n(bytes.begin() + 44, 8, std::byte{0});  // treasury can't be created
    repair_payload_crc(bytes);
    require_corrupt(decode_wal_frame(bytes), WalCodecError::invalid_payload);

    bytes = bytes_from_hex(goldens[2].hex);
    bytes[40] = std::byte{1};  // ACCOUNT_EXISTS incompatible with TRANSFER
    repair_payload_crc(bytes);
    require_corrupt(decode_wal_frame(bytes), WalCodecError::invalid_outcome);

    bytes = bytes_from_hex(goldens[2].hex);
    bytes[40] = std::byte{0xff};  // unknown outcome
    repair_payload_crc(bytes);
    require_corrupt(decode_wal_frame(bytes), WalCodecError::invalid_outcome);

    bytes = bytes_from_hex(goldens[2].hex);
    std::fill_n(bytes.begin() + 52, 8, std::byte{0});  // self transfer
    repair_payload_crc(bytes);
    require_corrupt(decode_wal_frame(bytes), WalCodecError::invalid_payload);

    bytes = bytes_from_hex(goldens[2].hex);
    std::fill_n(bytes.begin() + 60, 8, std::byte{0});  // amount zero
    repair_payload_crc(bytes);
    require_corrupt(decode_wal_frame(bytes), WalCodecError::invalid_payload);

    bytes = bytes_from_hex(goldens[2].hex);
    bytes[67] |= std::byte{0x80};  // amount > INT64_MAX
    repair_payload_crc(bytes);
    require_corrupt(decode_wal_frame(bytes), WalCodecError::invalid_payload);
}

void test_boundaries() {
    constexpr auto max = wal_max_value;
    const auto zero_id = WalRequestId{};
    const std::array<WalRecord, 6> valid{{
        {0, WalGenesis{max}},
        {max, WalCreate{create_id, WalOutcome::account_exists, max}},
        {max, WalTransfer{transfer_id, WalOutcome::applied, max, 0, max}},
        {1, WalTransfer{transfer_id, WalOutcome::account_not_found, 0, max, 1}},
        {1, WalTransfer{transfer_id, WalOutcome::insufficient_funds, max, 0, 1}},
        {1, WalTransfer{transfer_id, WalOutcome::balance_overflow, 0, max, 1}},
    }};
    for (const auto& record : valid) {
        auto result = encode_wal_frame(record);
        REQUIRE(result.ok());
        require_complete(decode_wal_frame(result.frame.view()), record, result.frame.size);
    }
    require_encode_error({1, WalGenesis{1}}, WalCodecError::invalid_sequence);
    require_encode_error({0, WalGenesis{0}}, WalCodecError::invalid_payload);
    require_encode_error({0, WalGenesis{max + 1}}, WalCodecError::invalid_payload);
    require_encode_error({0, WalCreate{create_id, WalOutcome::applied, 1}},
                         WalCodecError::invalid_sequence);
    require_encode_error({max + 1, WalCreate{create_id, WalOutcome::applied, 1}},
                         WalCodecError::invalid_sequence);
    require_encode_error({1, WalCreate{create_id, WalOutcome::applied, 0}},
                         WalCodecError::invalid_payload);
    require_encode_error({1, WalCreate{create_id, WalOutcome::applied, max + 1}},
                         WalCodecError::invalid_payload);
    require_encode_error({1, WalCreate{zero_id, WalOutcome::applied, 1}},
                         WalCodecError::invalid_payload);
    require_encode_error({1, WalCreate{create_id, WalOutcome::balance_overflow, 1}},
                         WalCodecError::invalid_outcome);
    require_encode_error({1, WalTransfer{zero_id, WalOutcome::applied, 0, 1, 1}},
                         WalCodecError::invalid_payload);
    require_encode_error({1, WalTransfer{transfer_id, WalOutcome::applied, 0, 0, 1}},
                         WalCodecError::invalid_payload);
    require_encode_error({1, WalTransfer{transfer_id, WalOutcome::applied, max + 1, 0, 1}},
                         WalCodecError::invalid_payload);
    require_encode_error({1, WalTransfer{transfer_id, WalOutcome::applied, 0, max + 1, 1}},
                         WalCodecError::invalid_payload);
    require_encode_error({1, WalTransfer{transfer_id, WalOutcome::applied, 0, 1, 0}},
                         WalCodecError::invalid_payload);
    require_encode_error({1, WalTransfer{transfer_id, WalOutcome::applied, 0, 1, max + 1}},
                         WalCodecError::invalid_payload);
    require_encode_error({1, WalTransfer{transfer_id, WalOutcome::account_exists, 0, 1, 1}},
                         WalCodecError::invalid_outcome);
    require_encode_error({1, WalTransfer{transfer_id, static_cast<WalOutcome>(65535), 0, 1, 1}},
                         WalCodecError::invalid_outcome);
}

void test_stream() {
    Bytes bytes;
    for (const auto& fixture : goldens) {
        auto frame = bytes_from_hex(fixture.hex);
        bytes.insert(bytes.end(), frame.begin(), frame.end());
    }
    std::size_t offset = 0;
    for (std::size_t i = 0; i < goldens.size(); ++i) {
        auto remaining = std::span<const std::byte>{bytes}.subspan(offset);
        const auto decoded = decode_wal_frame(remaining, i);
        const auto& fixture = goldens[i];
        require_complete(decoded, fixture.record, fixture.hex.size() / 2);
        offset += decoded.consumed;
    }
    REQUIRE(offset == bytes.size());
    require_incomplete(decode_wal_frame(std::span<const std::byte>{bytes}.subspan(offset)));
}
}  // namespace

int main(int argc, char** argv) {
    try {
        if (argc != 2) {
            throw std::runtime_error("expected a test name");
        }
        const std::string_view test{argv[1]};
        if (test == "crc") test_crc();
        else if (test == "goldens") test_goldens();
        else if (test == "prefixes") test_prefixes();
        else if (test == "corruption") test_corruption();
        else if (test == "semantic") test_semantic();
        else if (test == "boundaries") test_boundaries();
        else if (test == "stream") test_stream();
        else throw std::runtime_error("unknown test name");
        std::cout << test << ": passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
