#include "ledgerforge/storage/recovery.hpp"
#include "ledgerforge/storage/crc32c.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace ledgerforge::storage;
namespace domain = ledgerforge::domain;
namespace fs = std::filesystem;

namespace {

using Bytes = std::vector<std::byte>;

void check(bool condition, std::string_view message) {
    if (!condition) {
        throw std::runtime_error(std::string(message));
    }
}

template<class Exception, class Action>
void expect_exception(Action&& action, std::string_view message) {
    try {
        std::forward<Action>(action)();
    } catch (const Exception&) {
        return;
    }
    throw std::runtime_error(std::string(message));
}

class TestRoot {
public:
    TestRoot() {
        const auto suffix = std::chrono::steady_clock::now().time_since_epoch().count();
        for (int attempt = 0; attempt < 100; ++attempt) {
            auto path = fs::temp_directory_path() /
                        ("ledgerforge-recovery-test-" + std::to_string(suffix) + "-" +
                         std::to_string(attempt));
            if (fs::create_directory(path)) {
                root_ = std::move(path);
                return;
            }
        }
        throw std::runtime_error("could not create isolated recovery test root");
    }
    ~TestRoot() noexcept {
        // Only the unique exclusively created test-owned root, never user paths.
        std::error_code ec;
        fs::remove_all(root_, ec);
    }
    TestRoot(const TestRoot&) = delete;
    TestRoot& operator=(const TestRoot&) = delete;
    [[nodiscard]] fs::path next_path() { return root_ / ("case-" + std::to_string(next_++)); }

private:
    fs::path root_;
    std::size_t next_ = 0;
};

WalRequestId id(unsigned number) {
    WalRequestId result{};
    result[0] = static_cast<std::byte>(number & 0xffU);
    result[1] = static_cast<std::byte>((number >> 8U) & 0xffU);
    return result;
}

WalRecord create(std::uint64_t sequence, unsigned request, std::uint64_t account = 7,
                 WalOutcome outcome = WalOutcome::applied) {
    return {sequence, WalCreate{id(request), outcome, account}};
}

WalRecord transfer(std::uint64_t sequence, unsigned request, std::uint64_t from,
                   std::uint64_t to, std::uint64_t amount,
                   WalOutcome outcome = WalOutcome::applied) {
    return {sequence, WalTransfer{id(request), outcome, from, to, amount}};
}

Bytes encoded(const WalRecord& record) {
    const auto result = encode_wal_frame(record);
    check(result.ok(), "could not encode fixture");
    return {result.frame.view().begin(), result.frame.view().end()};
}

Bytes genesis(std::uint64_t supply = 1000) {
    return encoded({0, WalGenesis{supply}});
}

void append_bytes(Bytes& bytes, const Bytes& suffix) {
    bytes.insert(bytes.end(), suffix.begin(), suffix.end());
}

void append_record(Bytes& bytes, const WalRecord& record) {
    append_bytes(bytes, encoded(record));
}

Bytes with_suffix(Bytes bytes, const Bytes& suffix) {
    append_bytes(bytes, suffix);
    return bytes;
}

Bytes prefix(const Bytes& bytes, std::size_t size) {
    check(size <= bytes.size(), "invalid fixture prefix");
    return {bytes.begin(), bytes.begin() + static_cast<std::ptrdiff_t>(size)};
}

// Test fixture may intentionally violate the WAL contract. Use raw native
// file only while holding its real process lock; production Journal is never
// given an escape hatch for malformed records.
fs::path install(TestRoot& root, const Bytes& bytes) {
    auto directory = root.next_path();
    check(fs::create_directory(directory), "create fixture directory");
    auto lock = LedgerLock::acquire(directory);
    auto file = DurableFile::create_new(directory / "ledger.wal");
    file.write_all(0, bytes);
    file.sync();
    (void)sync_directory(directory);
    (void)sync_directory(directory.parent_path());
    return directory;
}

Bytes inspect_bytes(const fs::path& directory) {
    auto lock = LedgerLock::acquire(directory);
    auto file = DurableFile::open_existing(directory / "ledger.wal");
    const auto size = file.size();
    check(size < 1024U * 1024U, "native test WAL too large");
    Bytes bytes(static_cast<std::size_t>(size));
    const auto read = file.read_exact(0, bytes);
    check(read.bytes_read == bytes.size() && !read.eof, "fixture read changed unexpectedly");
    return bytes;
}

void expect_recovery_failure(Journal& journal, RecoveryFailure reason,
                             std::uint64_t offset,
                             std::optional<WalCodecError> codec_error = std::nullopt,
                             domain::Limits limits = {}) {
    bool rejected = false;
    try {
        (void)RecoveryScanner::recover(journal, limits);
    } catch (const RecoveryError& error) {
        check(error.offset() == offset, "incorrect recovery failure offset");
        check(error.reason() == reason, "incorrect recovery failure reason");
        check(error.codec_error() == codec_error, "incorrect recovery codec detail");
        check(std::string_view(error.what()).find(std::to_string(offset)) != std::string_view::npos,
              "recovery diagnostic omits offset");
        rejected = true;
    }
    check(rejected, "invalid WAL recovered successfully");
}

void expect_unchanged_failure(TestRoot& root, const Bytes& bytes,
                              RecoveryFailure reason, std::uint64_t offset,
                              std::optional<WalCodecError> codec_error = std::nullopt,
                              domain::Limits limits = {}) {
    const auto directory = install(root, bytes);
    auto journal = Journal::open_existing(directory);
    expect_recovery_failure(*journal, reason, offset, codec_error, limits);
    check(journal->state() == JournalState::recovery_required,
          "validation failure must never enable appending");
    const std::array one{create(1, 1)};
    expect_exception<std::logic_error>(
        [&] { journal->append(one); }, "append allowed after failed recovery");
    expect_exception<std::logic_error>(
        [&] { (void)journal->append_offset(); }, "failed recovery position published");
    journal->close();
    check(inspect_bytes(directory) == bytes, "failed recovery truncated or modified WAL");
}

void native_history() {
    TestRoot root;
    const std::array records{
        create(1, 1),
        transfer(2, 2, 7, 0, 5, WalOutcome::insufficient_funds),
        transfer(3, 3, 0, 7, 100),
        create(4, 4, 7, WalOutcome::account_exists),
        transfer(5, 5, 0, 99, 10, WalOutcome::account_not_found),
        create(6, 6, 99),
        transfer(7, 7, 7, 99, 30),
        transfer(8, 8, 99, 0, 10),
    };
    auto bytes = genesis();
    for (const auto& record : records) {
        append_record(bytes, record);
    }
    const auto directory = install(root, bytes);
    auto journal = Journal::open_existing(directory);
    auto recovered = RecoveryScanner::recover(*journal);
    check(recovered.ledger && recovered.scanned_size == bytes.size() &&
              recovered.valid_end == bytes.size() && !recovered.repaired_tail &&
              journal->state() == JournalState::ready &&
              journal->append_offset() == bytes.size() && journal->last_sequence() == 8,
          "valid history recovery result/gate");
    const auto info = recovered.ledger->info();
    check(info.supply == 1000 && info.sequence == 8 && info.account_count == 3 &&
              info.mutation_count == 8 && recovered.ledger->balance(0) == 910 &&
              recovered.ledger->balance(7) == 70 && recovered.ledger->balance(99) == 20,
          "recovered state or fixed supply mismatch");

    const domain::Mutation insufficient{id(2), domain::Transfer{7, 0, 5}};
    const auto sticky_funds = recovered.ledger->classify(insufficient);
    check(sticky_funds.replayed && sticky_funds.status == domain::Status::insufficient_funds &&
              sticky_funds.sequence == 2 && !sticky_funds.needs_record,
          "insufficient funds rejection lost after new funding");
    const domain::Mutation missing{id(5), domain::Transfer{0, 99, 10}};
    const auto sticky_missing = recovered.ledger->classify(missing);
    check(sticky_missing.replayed && sticky_missing.status == domain::Status::account_not_found &&
              sticky_missing.sequence == 5 && !sticky_missing.needs_record,
          "missing-account rejection lost after account creation");
    const domain::Mutation duplicate_account{id(4), domain::CreateAccount{7}};
    const auto sticky_exists = recovered.ledger->classify(duplicate_account);
    check(sticky_exists.replayed && sticky_exists.status == domain::Status::account_exists &&
              sticky_exists.sequence == 4, "account-exists rejection lost");
    expect_recovery_failure(*journal, RecoveryFailure::invalid_state, 0);
    check(journal->state() == JournalState::ready && journal->last_sequence() == 8,
          "repeated recover modified ready journal");

    // Demonstrate physical append after verified scanner barrier. This is a
    // test, not the later synchronous durable command coordinator.
    const std::array extra{transfer(9, 9, 0, 7, 5)};
    journal->append(extra);
    journal->sync();
    append_record(bytes, extra[0]);
    journal->close();
    check(inspect_bytes(directory) == bytes, "ready append corrupted prior history");
    auto reopened = Journal::open_existing(directory);
    auto again = RecoveryScanner::recover(*reopened);
    check(again.ledger->info().sequence == 9 && again.ledger->info().mutation_count == 9 &&
              again.ledger->balance(0) == 905 && again.ledger->balance(7) == 75 &&
              again.ledger->balance(99) == 20, "reopen after appended transfer");
    reopened->close();
    expect_recovery_failure(*reopened, RecoveryFailure::invalid_state, 0);
    std::cout << "native history: exact replay, balances, sticky receipts, ready append/reopen OK\n";
}

void truncations() {
    TestRoot root;
    const auto opening = genesis();
    for (std::size_t cut = 0; cut < opening.size(); ++cut) {
        expect_unchanged_failure(root, prefix(opening, cut),
                                 cut == 0 ? RecoveryFailure::missing_genesis
                                          : RecoveryFailure::incomplete_genesis,
                                 0, cut == 0 ? std::nullopt
                                             : std::optional{WalCodecError::short_input});
    }

    auto complete_prefix = opening;
    append_record(complete_prefix, create(1, 1));
    const std::array endings{create(2, 2, 9), transfer(2, 2, 0, 7, 55)};
    for (const auto& ending : endings) {
        const auto frame = encoded(ending);
        // Every possible final prefix including 0 (clean boundary) and full
        // frame (complete and must replay, never truncate). Use exact physical
        // size as configured WAL cap to prove legal EOF reading at the cap.
        for (std::size_t cut = 0; cut <= frame.size(); ++cut) {
            const auto bytes = with_suffix(complete_prefix, prefix(frame, cut));
            const auto directory = install(root, bytes);
            auto journal = Journal::open_existing(directory, JournalLimits{bytes.size(), 64});
            auto result = RecoveryScanner::recover(*journal);
            const bool full = cut == frame.size();
            const auto& expected = full ? bytes : complete_prefix;
            check(result.scanned_size == bytes.size() && result.valid_end == expected.size() &&
                      result.repaired_tail == (cut != 0 && !full) &&
                      journal->state() == JournalState::ready &&
                      journal->append_offset() == expected.size() &&
                      journal->last_sequence() == (full ? 2 : 1) &&
                      result.ledger->info().sequence == (full ? 2 : 1),
                  "incorrect every-byte tail decision");
            if (std::holds_alternative<WalCreate>(ending.payload)) {
                check(result.ledger->balance(9) == (full ? std::optional<domain::Amount>{0}
                                                        : std::nullopt),
                      "torn create incorrectly applied");
            } else {
                check(result.ledger->balance(0) == (full ? 945 : 1000) &&
                          result.ledger->balance(7) == (full ? 55 : 0),
                      "torn transfer incorrectly applied");
            }
            journal->close();
            check(inspect_bytes(directory) == expected, "repair did not preserve exact valid prefix");
            // Reopening the repaired file uses the clean path and leaves it
            // unchanged. Test a representative repaired header and payload.
            if (cut == 7 || cut == 30) {
                auto reopened = Journal::open_existing(directory);
                auto clean = RecoveryScanner::recover(*reopened);
                check(!clean.repaired_tail && clean.scanned_size == expected.size() &&
                          clean.valid_end == expected.size(),
                      "repaired WAL did not reopen as clean");
            }
        }
    }
    std::cout << "truncations: all genesis bytes fail unchanged; every final create/transfer prefix repaired exactly (or complete replay)\n";
}

void write_u32(Bytes& bytes, std::size_t offset, std::uint32_t value) {
    check(offset <= bytes.size() && bytes.size() - offset >= 4, "fixture write bound");
    for (unsigned i = 0; i < 4; ++i) {
        bytes[offset + i] = static_cast<std::byte>((value >> (8U * i)) & 0xffU);
    }
}

void recompute_crc(Bytes& frame) {
    check(frame.size() >= wal_header_size + wal_trailer_size, "fixture frame too short");
    write_u32(frame, 20, crc32c(std::span<const std::byte>{frame}.first(20)));
    const auto checksum_offset = frame.size() - wal_trailer_size;
    write_u32(frame, checksum_offset,
              crc32c(std::span<const std::byte>{frame}.first(checksum_offset)));
}

void corruption() {
    TestRoot root;
    auto complete_prefix = genesis();
    append_record(complete_prefix, create(1, 1));
    const auto offset = static_cast<std::uint64_t>(complete_prefix.size());
    const auto frame = encoded(create(2, 2, 9));
    struct Mutation {
        std::size_t index;
        std::byte value;
        bool recompute;
        WalCodecError error;
    };
    const std::array bad_fields{
        Mutation{0, std::byte{0}, false, WalCodecError::invalid_magic},
        Mutation{4, std::byte{2}, false, WalCodecError::unsupported_version},
        Mutation{6, std::byte{99}, false, WalCodecError::unknown_type},
        Mutation{8, std::byte{0}, false, WalCodecError::invalid_length},
        Mutation{12, std::byte{3}, false, WalCodecError::sequence_mismatch},
        Mutation{20, frame[20] ^ std::byte{1}, false, WalCodecError::invalid_header_crc},
        Mutation{24, frame[24] ^ std::byte{1}, false, WalCodecError::invalid_frame_crc},
        Mutation{frame.size() - wal_trailer_size, frame[frame.size() - wal_trailer_size] ^ std::byte{1},
                 false, WalCodecError::invalid_frame_crc},
        Mutation{frame.size() - 1, frame.back() ^ std::byte{1}, false, WalCodecError::invalid_trailer},
        Mutation{42, std::byte{1}, true, WalCodecError::invalid_reserved},
        Mutation{40, std::byte{4}, true, WalCodecError::invalid_outcome},
        Mutation{44, std::byte{0}, true, WalCodecError::invalid_payload},
    };
    for (const auto& change : bad_fields) {
        auto malformed = frame;
        malformed[change.index] = change.value;
        if (change.recompute) {
            recompute_crc(malformed);
        }
        expect_unchanged_failure(root, with_suffix(complete_prefix, malformed),
                                 RecoveryFailure::corrupt_frame, offset, change.error);
        // A bad complete interior frame followed by a plausible valid frame
        // must never be treated as a torn tail or skipped.
        auto interior = with_suffix(complete_prefix, malformed);
        append_record(interior, create(3, 3, 10));
        expect_unchanged_failure(root, interior, RecoveryFailure::corrupt_frame, offset, change.error);
    }

    // Malformed complete header fields are corrupt even when the remaining
    // payload is physically incomplete. These are not repairable short writes.
    const std::array bad_short{
        std::pair{bad_fields[0], std::size_t{1}},
        std::pair{bad_fields[1], std::size_t{6}},
        std::pair{bad_fields[2], std::size_t{8}},
        std::pair{bad_fields[3], std::size_t{12}},
        std::pair{bad_fields[4], std::size_t{20}},
        std::pair{bad_fields[5], std::size_t{24}},
    };
    for (const auto& [change, count] : bad_short) {
        auto malformed = frame;
        malformed[change.index] = change.value;
        expect_unchanged_failure(root, with_suffix(complete_prefix, prefix(malformed, count)),
                                 RecoveryFailure::corrupt_frame, offset, change.error);
    }

    auto invalid_genesis = genesis();
    std::fill_n(invalid_genesis.begin() + static_cast<std::ptrdiff_t>(wal_header_size), 8,
                std::byte{0});
    recompute_crc(invalid_genesis);
    expect_unchanged_failure(root, invalid_genesis, RecoveryFailure::corrupt_frame, 0,
                             WalCodecError::invalid_payload);
    expect_unchanged_failure(root, encoded(create(1, 1)), RecoveryFailure::corrupt_frame, 0,
                             WalCodecError::sequence_mismatch);

    // Known second-genesis type must not be accepted as an incomplete
    // mutation header before the codec can inspect its complete sequence.
    const auto second_genesis = genesis();
    for (std::size_t cut = 7; cut < 20; ++cut) {
        expect_unchanged_failure(root, with_suffix(complete_prefix, prefix(second_genesis, cut)),
                                 RecoveryFailure::unexpected_genesis, offset);
    }
    for (std::size_t cut = 20; cut <= second_genesis.size(); ++cut) {
        expect_unchanged_failure(root, with_suffix(complete_prefix, prefix(second_genesis, cut)),
                                 RecoveryFailure::corrupt_frame, offset,
                                 WalCodecError::sequence_mismatch);
    }

    for (const auto& record : {create(3, 2, 9), create(1, 2, 9)}) {
        expect_unchanged_failure(root, with_suffix(complete_prefix, encoded(record)),
                                 RecoveryFailure::corrupt_frame, offset,
                                 WalCodecError::sequence_mismatch);
    }

    // Valid bytes and checksums, but prior state or global request identity
    // contradicts the recorded decision. Codec success is not replay success.
    const std::array semantic_bad{
        create(2, 1),                         // repeated identical request
        create(2, 1, 9),                      // conflicting immutable ID
        create(2, 2, 9, WalOutcome::account_exists),
        create(2, 2, 7),                      // account already created
        transfer(2, 2, 0, 77, 5),             // missing destination
        transfer(2, 2, 7, 0, 5),              // insufficient source
        transfer(2, 2, 0, 7, 5, WalOutcome::balance_overflow),
        transfer(2, 2, 0, 7, 5, WalOutcome::insufficient_funds),
    };
    for (const auto& record : semantic_bad) {
        const auto complete = encoded(record); // valid canonical frame and CRC
        expect_unchanged_failure(root, with_suffix(complete_prefix, complete),
                                 RecoveryFailure::replay_mismatch, offset);
        auto interior = with_suffix(complete_prefix, complete);
        append_record(interior, create(3, 3, 10));
        expect_unchanged_failure(root, interior, RecoveryFailure::replay_mismatch, offset);
    }

    std::cout << "corruption: all complete final/interior/header contradictions, second genesis, gaps, valid-CRC semantic mismatches fail unchanged\n";
}

void limits() {
    TestRoot root;
    const auto opening = genesis();
    auto with_create = opening;
    append_record(with_create, create(1, 1));
    auto with_rejection = with_create;
    append_record(with_rejection, transfer(2, 2, 7, 0, 5, WalOutcome::insufficient_funds));

    expect_unchanged_failure(root, with_create, RecoveryFailure::capacity_exceeded,
                             opening.size(), std::nullopt, domain::Limits{1, 10});
    expect_unchanged_failure(root, with_create, RecoveryFailure::capacity_exceeded,
                             opening.size(), std::nullopt, domain::Limits{2, 0});
    expect_unchanged_failure(root, with_rejection, RecoveryFailure::capacity_exceeded,
                             with_create.size(), std::nullopt, domain::Limits{2, 1});
    auto capacity_tail = with_create;
    const auto valid_tail = encoded(transfer(2, 2, 0, 7, 7));
    append_bytes(capacity_tail, prefix(valid_tail, 30));
    expect_unchanged_failure(root, capacity_tail, RecoveryFailure::capacity_exceeded,
                             opening.size(), std::nullopt, domain::Limits{1, 10});

    const auto invalid_directory = install(root, opening);
    auto invalid = Journal::open_existing(invalid_directory);
    expect_recovery_failure(*invalid, RecoveryFailure::invalid_limits, 0,
                            std::nullopt, domain::Limits{0, 10});
    check(invalid->state() == JournalState::recovery_required, "invalid limits changed state");
    auto empty = RecoveryScanner::recover(*invalid, domain::Limits{1, 0});
    check(empty.ledger->info().account_count == 1 && empty.ledger->info().mutation_count == 0 &&
              empty.ledger->balance(0) == 1000 && invalid->state() == JournalState::ready,
          "genesis-only ledger at zero mutation capacity");
    invalid->close();

    const auto exact_directory = install(root, with_rejection);
    auto exact = Journal::open_existing(exact_directory, JournalLimits{with_rejection.size(), 64});
    auto exact_result = RecoveryScanner::recover(*exact, domain::Limits{2, 2});
    const domain::Mutation rejected{id(2), domain::Transfer{7, 0, 5}};
    check(exact_result.ledger->info().account_count == 2 &&
              exact_result.ledger->info().mutation_count == 2 &&
              exact_result.ledger->classify(rejected).status == domain::Status::insufficient_funds &&
              exact_result.ledger->classify(rejected).replayed,
          "exact account/mutation/WAL caps not supported");
    exact->close();
    expect_exception<JournalCapacityError>(
        [&] { (void)Journal::open_existing(exact_directory, JournalLimits{opening.size(), 64}); },
        "smaller physical WAL cap silently accepted");
    check(inspect_bytes(exact_directory) == with_rejection, "configured cap silently truncated WAL");

    auto max = genesis(wal_max_value);
    append_record(max, create(1, 1));
    append_record(max, transfer(2, 2, 0, 7, wal_max_value));
    const auto max_directory = install(root, max);
    auto max_journal = Journal::open_existing(max_directory);
    auto max_result = RecoveryScanner::recover(*max_journal);
    check(max_result.ledger->info().supply == wal_max_value &&
              max_result.ledger->balance(0) == 0 &&
              max_result.ledger->balance(7) == wal_max_value,
          "INT64_MAX fixed-supply replay/invariant sum");
    std::cout << "limits: exact and undersized account/mutation/WAL caps, zero mutation genesis, max supply OK\n";
}

} // namespace

int main(int argc, char** argv) {
    try {
        const std::string_view selected = argc == 2 ? std::string_view(argv[1]) : "all";
        if (selected == "all" || selected == "native_history") {
            native_history();
        }
        if (selected == "all" || selected == "truncations") {
            truncations();
        }
        if (selected == "all" || selected == "corruption") {
            corruption();
        }
        if (selected == "all" || selected == "limits") {
            limits();
        }
        check(selected == "all" || selected == "native_history" || selected == "truncations" ||
                  selected == "corruption" || selected == "limits", "unknown recovery test name");
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "recovery tests failed: " << error.what() << '\n';
        return 1;
    }
}
