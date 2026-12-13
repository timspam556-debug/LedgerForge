#include <ledgerforge/engine/serial_ledger.hpp>
#include <ledgerforge/storage/wal_codec.hpp>
#include <ledgerforge/storage/recovery.hpp>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>

using namespace ledgerforge;
using namespace ledgerforge::engine;
using domain::Status;
namespace fs = std::filesystem;

namespace {
#define CHECK(...) do { \
    if (!(__VA_ARGS__)) { \
        std::cerr << __FILE__ << ':' << __LINE__ << ": " #__VA_ARGS__ << '\n'; \
        std::exit(1); \
    } \
} while (false)

constexpr std::uint64_t genesis_bytes = 40;
constexpr std::uint64_t create_bytes = 60;
constexpr std::uint64_t transfer_bytes = 76;

class TempRoot {
public:
    TempRoot() {
        const auto token = std::chrono::steady_clock::now().time_since_epoch().count();
        for (int attempt = 0; attempt < 100; ++attempt) {
            path_ = fs::temp_directory_path() /
                    ("ledgerforge-serial-" + std::to_string(token) + "-" + std::to_string(attempt));
            if (fs::create_directory(path_)) {
                return;
            }
        }
        throw std::runtime_error("cannot create isolated serial test directory");
    }
    ~TempRoot() {
        std::error_code error;
        fs::remove_all(path_, error);
    }
    TempRoot(const TempRoot&) = delete;
    TempRoot& operator=(const TempRoot&) = delete;
    [[nodiscard]] fs::path ledger(std::string_view name = "ledger") const {
        return path_ / std::string(name);
    }

private:
    fs::path path_;
};

domain::RequestId rid(unsigned key) {
    domain::RequestId value{};
    value.back() = static_cast<std::byte>(key);
    return value;
}

domain::Mutation create(unsigned key, domain::AccountId account) {
    return {rid(key), domain::CreateAccount{account}};
}

domain::Mutation transfer(unsigned key, domain::AccountId source,
                          domain::AccountId destination, domain::Amount amount) {
    return {rid(key), domain::Transfer{source, destination, amount}};
}

std::uint64_t physical_size(const fs::path& directory) {
    return fs::file_size(directory / "ledger.wal");
}

template <typename Exception = std::exception, typename F>
void must_throw(F&& call) {
    bool thrown = false;
    try {
        call();
    } catch (const Exception&) {
        thrown = true;
    }
    CHECK(thrown);
}

void fresh(SerialLedger& ledger, const fs::path& directory, const domain::Mutation& mutation,
           Status status, domain::CommitSeq seq) {
    const auto before = physical_size(directory);
    const auto record_bytes = std::holds_alternative<domain::CreateAccount>(mutation.payload) ?
                              create_bytes : transfer_bytes;
    const auto decision = ledger.submit(mutation);
    CHECK(decision == domain::Decision{status, seq, false, false});
    CHECK(ledger.state() == SerialState::ready);
    CHECK(physical_size(directory) == before + record_bytes);
    const auto info = ledger.get_status();
    CHECK(info.sequence == seq && info.mutation_count == seq);
    const auto outcome = ledger.get_outcome(mutation.request_id);
    CHECK(outcome.request_id == mutation.request_id);
    CHECK(outcome.observed_seq == seq);
    CHECK(outcome.receipt == domain::Receipt{mutation, status, seq});
}

void nonfresh(SerialLedger& ledger, const fs::path& directory,
              const domain::Mutation& mutation, const domain::Decision& expected) {
    const auto before = physical_size(directory);
    const auto snapshot = ledger.get_status();
    const auto outcome = ledger.get_outcome(
        domain::valid_request_id(mutation.request_id) ? mutation.request_id : rid(255));
    CHECK(ledger.submit(mutation) == expected);
    CHECK(physical_size(directory) == before);
    CHECK(ledger.get_status() == snapshot);
    CHECK(ledger.get_outcome(outcome.request_id).receipt == outcome.receipt);
    CHECK(ledger.state() == SerialState::ready);
}

void check_namespace_barriers(const SerialInitResult& result) {
#ifdef _WIN32
    CHECK(result.ledger_directory_sync == storage::DirectorySyncResult::unsupported_on_windows);
    CHECK(result.parent_directory_sync == storage::DirectorySyncResult::unsupported_on_windows);
#else
    CHECK(result.ledger_directory_sync == storage::DirectorySyncResult::synced);
    CHECK(result.parent_directory_sync == storage::DirectorySyncResult::synced);
#endif
}

void native_history() {
    TempRoot root;
    const auto directory = root.ledger();
    auto initialized = SerialLedger::initialize(directory, domain::max_value);
    check_namespace_barriers(initialized);
    auto& ledger = *initialized.ledger;
    CHECK(ledger.state() == SerialState::ready);
    CHECK(ledger.get_status() == domain::LedgerInfo{domain::max_value, 0, 1, 0});
    CHECK(ledger.get_account(0).balance == domain::max_value);
    CHECK(ledger.get_account(0).observed_seq == 0);
    CHECK(!ledger.get_account(42).balance);
    CHECK(!ledger.get_outcome(rid(1)).receipt);
    CHECK(physical_size(directory) == genesis_bytes);
    must_throw<std::invalid_argument>([&] { (void)ledger.get_account(domain::max_value + 1U); });
    must_throw<std::invalid_argument>([&] { (void)ledger.get_outcome(domain::RequestId{}); });

    fresh(ledger, directory, create(1, domain::max_value), Status::applied, 1);
    fresh(ledger, directory, create(2, 42), Status::applied, 2);
    const auto rejected = transfer(3, domain::max_value, 42, 1);
    fresh(ledger, directory, rejected, Status::insufficient_funds, 3);
    fresh(ledger, directory, transfer(4, 0, domain::max_value, domain::max_value),
          Status::applied, 4);
    nonfresh(ledger, directory, rejected, {Status::insufficient_funds, 3, true, false});
    const auto payment = transfer(5, domain::max_value, 42, domain::max_value);
    fresh(ledger, directory, payment, Status::applied, 5);
    nonfresh(ledger, directory, payment, {Status::applied, 5, true, false});
    nonfresh(ledger, directory, create(5, 7), {Status::id_conflict, 5, false, false});
    nonfresh(ledger, directory, transfer(5, 0, 42, 0), {Status::invalid_request, {}, false, false});
    fresh(ledger, directory, create(6, 42), Status::account_exists, 6);
    CHECK(ledger.get_status() == domain::LedgerInfo{domain::max_value, 6, 3, 6});
    CHECK(ledger.get_account(0).balance == 0);
    CHECK(ledger.get_account(domain::max_value).balance == 0);
    CHECK(ledger.get_account(42).balance == domain::max_value);
    CHECK(ledger.get_account(42).observed_seq == 6);
    CHECK(!ledger.get_account(11).balance);
    CHECK(physical_size(directory) == genesis_bytes + 3U * create_bytes + 3U * transfer_bytes);

    const auto size = physical_size(directory);
    ledger.close();
    CHECK(physical_size(directory) == size);
    auto reopened = SerialLedger::open_existing(directory);
    auto& recovered = *reopened.ledger;
    CHECK(reopened.scanned_size == size && reopened.valid_end == size && !reopened.repaired_tail);
    CHECK(recovered.get_status() == domain::LedgerInfo{domain::max_value, 6, 3, 6});
    CHECK(recovered.get_account(0).balance == 0);
    CHECK(recovered.get_account(42).balance == domain::max_value);
    CHECK(recovered.get_account(domain::max_value).balance == 0);
    CHECK(recovered.get_outcome(rid(3)).receipt ==
          domain::Receipt{rejected, Status::insufficient_funds, 3});
    CHECK(recovered.get_outcome(rid(6)).receipt ==
          domain::Receipt{create(6, 42), Status::account_exists, 6});
    nonfresh(recovered, directory, rejected, {Status::insufficient_funds, 3, true, false});
    nonfresh(recovered, directory, payment, {Status::applied, 5, true, false});
    nonfresh(recovered, directory, create(5, 7), {Status::id_conflict, 5, false, false});
    fresh(recovered, directory, transfer(7, 42, 0, domain::max_value), Status::applied, 7);
    CHECK(recovered.get_account(0).balance == domain::max_value);
    CHECK(recovered.get_account(42).balance == 0);
    recovered.close();
}

void capacity() {
    TempRoot root;
    const auto directory = root.ledger("exact");
    const auto exact_cap = genesis_bytes + create_bytes + transfer_bytes;
    const SerialLimits limits{domain::Limits{}, storage::JournalLimits{exact_cap, 1}};
    auto initialized = SerialLedger::initialize(directory, 10, limits);
    auto& ledger = *initialized.ledger;
    fresh(ledger, directory, create(1, 1), Status::applied, 1);
    const auto payment = transfer(2, 0, 1, 10);
    fresh(ledger, directory, payment, Status::applied, 2);
    CHECK(physical_size(directory) == exact_cap);
    nonfresh(ledger, directory, create(3, 2), {Status::capacity, {}, false, false});
    nonfresh(ledger, directory, transfer(3, 0, 1, 1), {Status::capacity, {}, false, false});
    nonfresh(ledger, directory, payment, {Status::applied, 2, true, false});
    nonfresh(ledger, directory, transfer(2, 0, 1, 9), {Status::id_conflict, 2, false, false});
    nonfresh(ledger, directory, transfer(2, 0, 1, 0), {Status::invalid_request, {}, false, false});
    CHECK(ledger.get_account(0).balance == 0);
    CHECK(ledger.get_account(1).balance == 10);
    CHECK(!ledger.get_outcome(rid(3)).receipt);
    ledger.close();

    auto undersized = limits;
    --undersized.journal_limits.max_wal_bytes;
    must_throw([&] { (void)SerialLedger::open_existing(directory, undersized); });
    CHECK(physical_size(directory) == exact_cap);
    auto reopened = SerialLedger::open_existing(directory, limits);
    CHECK(reopened.ledger->get_status() == domain::LedgerInfo{10, 2, 2, 2});
    nonfresh(*reopened.ledger, directory, payment, {Status::applied, 2, true, false});
    nonfresh(*reopened.ledger, directory, create(3, 2), {Status::capacity, {}, false, false});
    reopened.ledger->close();

    // A transfer that misses the byte cap by exactly one is transient and
    // does not retain the ID. A smaller create can still fit under the same ID.
    const auto almost = root.ledger("one-short");
    auto smaller = limits;
    --smaller.journal_limits.max_wal_bytes;
    auto one_short = SerialLedger::initialize(almost, 10, smaller);
    fresh(*one_short.ledger, almost, create(1, 1), Status::applied, 1);
    nonfresh(*one_short.ledger, almost, payment, {Status::capacity, {}, false, false});
    CHECK(one_short.ledger->get_account(0).balance == 10);
    CHECK(one_short.ledger->get_account(1).balance == 0);
    fresh(*one_short.ledger, almost, create(2, 2), Status::applied, 2);
    CHECK(physical_size(almost) == genesis_bytes + 2U * create_bytes);

    const auto constrained = root.ledger("domain-limits");
    const SerialLimits domain_caps{domain::Limits{2, 3}, {}};
    auto capped = SerialLedger::initialize(constrained, 100, domain_caps);
    auto& limited = *capped.ledger;
    fresh(limited, constrained, create(1, 1), Status::applied, 1);
    nonfresh(limited, constrained, create(2, 2), {Status::capacity, {}, false, false});
    // Existing create rejection still meaningful at account capacity.
    fresh(limited, constrained, create(2, 1), Status::account_exists, 2);
    fresh(limited, constrained, transfer(3, 0, 1, 100), Status::applied, 3);
    nonfresh(limited, constrained, transfer(4, 1, 0, 100), {Status::capacity, {}, false, false});
    nonfresh(limited, constrained, create(2, 1), {Status::account_exists, 2, true, false});
    nonfresh(limited, constrained, create(2, 2), {Status::id_conflict, 2, false, false});
    CHECK(limited.get_account(0).balance == 0);
    CHECK(limited.get_account(1).balance == 100);
    limited.close();
    auto smaller_domain = domain_caps;
    smaller_domain.domain_limits.max_mutations = 2;
    must_throw([&] { (void)SerialLedger::open_existing(constrained, smaller_domain); });
    auto recovered = SerialLedger::open_existing(constrained, domain_caps);
    CHECK(recovered.ledger->get_status() == domain::LedgerInfo{100, 3, 2, 3});

    const auto genesis_only = root.ledger("genesis-only");
    const SerialLimits no_mutations{domain::Limits{1, 0}, storage::JournalLimits{genesis_bytes, 1}};
    auto exhausted = SerialLedger::initialize(genesis_only, 1, no_mutations);
    nonfresh(*exhausted.ledger, genesis_only, create(1, 1), {Status::capacity, {}, false, false});
    CHECK(exhausted.ledger->get_status() == domain::LedgerInfo{1, 0, 1, 0});
}

void lifecycle() {
    TempRoot root;
    const auto directory = root.ledger();
    must_throw<std::invalid_argument>([&] { (void)SerialLedger::initialize(directory, 0); });
    CHECK(!fs::exists(directory));
    must_throw<std::invalid_argument>([&] { (void)SerialLedger::initialize(directory, domain::max_value + 1U); });
    CHECK(!fs::exists(directory));
    must_throw<std::invalid_argument>([&] {
        (void)SerialLedger::initialize(directory, 1, SerialLimits{domain::Limits{0, 10}, {}});
    });
    CHECK(!fs::exists(directory));
    must_throw<std::invalid_argument>([&] {
        (void)SerialLedger::initialize(directory, 1,
            SerialLimits{domain::Limits{}, storage::JournalLimits{genesis_bytes - 1U, 1}});
    });
    CHECK(!fs::exists(directory));
    must_throw([&] { (void)SerialLedger::open_existing(directory); });
    CHECK(!fs::exists(directory));

    {
        auto initialized = SerialLedger::initialize(directory, 100);
        fresh(*initialized.ledger, directory, create(1, 42), Status::applied, 1);
        const auto size = physical_size(directory);
        must_throw([&] { (void)SerialLedger::initialize(directory, 1); });
        must_throw([&] { (void)SerialLedger::open_existing(directory); });
        CHECK(physical_size(directory) == size);
        CHECK(initialized.ledger->get_status() == domain::LedgerInfo{100, 1, 2, 1});
        // Destruction without explicit close releases ownership; no implicit commit.
    }

    auto reopened = SerialLedger::open_existing(directory);
    CHECK(reopened.ledger->get_status() == domain::LedgerInfo{100, 1, 2, 1});
    const auto size = physical_size(directory);
    reopened.ledger->close();
    reopened.ledger->close();
    CHECK(reopened.ledger->state() == SerialState::closed);
    CHECK(physical_size(directory) == size);
    must_throw<std::logic_error>([&] { (void)reopened.ledger->submit(create(2, 2)); });
    must_throw<std::logic_error>([&] { (void)reopened.ledger->get_account(0); });
    must_throw<std::logic_error>([&] { (void)reopened.ledger->get_outcome(rid(1)); });
    must_throw<std::logic_error>([&] { (void)reopened.ledger->get_status(); });
    CHECK(physical_size(directory) == size);

    // Reopen facade must preserve the scanner's actual torn-tail metadata.
    // Append only a valid prefix while no owner holds the lock, in this temp root.
    const auto encoded = storage::encode_wal_frame(storage::WalRecord{
        2, storage::WalTransfer{rid(2), storage::WalOutcome::applied, 0, 42, 25}});
    CHECK(encoded.ok());
    constexpr std::size_t prefix = 15;
    {
        std::ofstream file(directory / "ledger.wal", std::ios::binary | std::ios::app);
        CHECK(static_cast<bool>(file));
        file.write(reinterpret_cast<const char*>(encoded.frame.bytes.data()),
                   static_cast<std::streamsize>(prefix));
        file.close();
        CHECK(static_cast<bool>(file));
    }
    CHECK(physical_size(directory) == size + prefix);
    auto repaired = SerialLedger::open_existing(directory);
    CHECK(repaired.scanned_size == size + prefix);
    CHECK(repaired.valid_end == size && repaired.repaired_tail);
    CHECK(physical_size(directory) == size);
    CHECK(repaired.ledger->get_status() == domain::LedgerInfo{100, 1, 2, 1});
    CHECK(!repaired.ledger->get_outcome(rid(2)).receipt);
    fresh(*repaired.ledger, directory, transfer(2, 0, 42, 25), Status::applied, 2);
    repaired.ledger->close();

    // Complete corruption must deny startup, not initialize or repair over it.
    const auto original_size = physical_size(directory);
    {
        std::fstream file(directory / "ledger.wal",
                          std::ios::binary | std::ios::in | std::ios::out);
        CHECK(static_cast<bool>(file));
        file.put('X');
        file.close();
        CHECK(static_cast<bool>(file));
    }
    must_throw<storage::RecoveryError>([&] { (void)SerialLedger::open_existing(directory); });
    CHECK(physical_size(directory) == original_size);
    must_throw([&] { (void)SerialLedger::initialize(directory, 100); });
    CHECK(physical_size(directory) == original_size);
}
} // namespace

int main(int argc, char** argv) {
    CHECK(argc == 2);
    const std::string_view test = argv[1];
    if (test == "native_history") {
        native_history();
    } else if (test == "capacity") {
        capacity();
    } else if (test == "lifecycle") {
        lifecycle();
    } else {
        CHECK(false);
    }
    std::cout << "serial " << test << " passed\n";
}
