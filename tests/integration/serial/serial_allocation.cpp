#include <ledgerforge/engine/serial_ledger.hpp>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <new>
#include <stdexcept>
#include <string>

using namespace ledgerforge;
using namespace ledgerforge::engine;
namespace fs = std::filesystem;

namespace {
int fail_after = -1;
}

void* operator new(std::size_t size) {
    if (fail_after == 0) {
        throw std::bad_alloc{};
    }
    if (fail_after > 0) {
        --fail_after;
    }
    if (void* allocation = std::malloc(size == 0 ? 1 : size)) {
        return allocation;
    }
    throw std::bad_alloc{};
}

void operator delete(void* pointer) noexcept {
    std::free(pointer);
}

void operator delete(void* pointer, std::size_t) noexcept {
    std::free(pointer);
}

namespace {
#define CHECK(...) do { \
    if (!(__VA_ARGS__)) { \
        std::cerr << __FILE__ << ':' << __LINE__ << ": " #__VA_ARGS__ << '\n'; \
        std::exit(1); \
    } \
} while (false)

class TempRoot {
public:
    TempRoot() {
        const auto token = std::chrono::steady_clock::now().time_since_epoch().count();
        for (int attempt = 0; attempt < 100; ++attempt) {
            path_ = fs::temp_directory_path() /
                    ("ledgerforge-serial-alloc-" + std::to_string(token) + "-" + std::to_string(attempt));
            if (fs::create_directory(path_)) {
                return;
            }
        }
        throw std::runtime_error("cannot create isolated allocation test directory");
    }
    ~TempRoot() {
        std::error_code error;
        fs::remove_all(path_, error);
    }
    [[nodiscard]] fs::path ledger(int position) const {
        return path_ / std::to_string(position);
    }

private:
    fs::path path_;
};

void allocation_failure_prewrite() {
    TempRoot root;
    unsigned failures = 0;
    bool passed = false;
    for (int position = 0; position < 20; ++position) {
        const auto directory = root.ledger(position);
        auto initialized = SerialLedger::initialize(directory, 100);
        auto& ledger = *initialized.ledger;
        domain::RequestId request_id{};
        request_id.back() = std::byte{1};
        const domain::Mutation request{request_id, domain::CreateAccount{42}};
        const auto snapshot = ledger.get_status();
        const auto size = fs::file_size(directory / "ledger.wal");

        domain::Decision decision{domain::Status::invalid_request, {}, false, false};
        fail_after = position;
        try {
            decision = ledger.submit(request);
        } catch (...) {
            fail_after = -1;
            throw; // Only the fresh hidden apply allocation path is safe-transient.
        }
        fail_after = -1;
        if (decision.status == domain::Status::unavailable) {
            ++failures;
            CHECK(decision == domain::Decision{domain::Status::unavailable, {}, false, false});
            CHECK(ledger.state() == SerialState::ready);
            CHECK(ledger.get_status() == snapshot);
            CHECK(fs::file_size(directory / "ledger.wal") == size);
            CHECK(!ledger.get_account(42).balance);
            CHECK(!ledger.get_outcome(request_id).receipt);
            // Strong guarantee means same request is not recorded; retry is fresh.
            decision = ledger.submit(request);
        } else {
            passed = true;
        }

        CHECK(decision == domain::Decision{domain::Status::applied, 1, false, false});
        CHECK(ledger.state() == SerialState::ready);
        CHECK(ledger.get_status() == domain::LedgerInfo{100, 1, 2, 1});
        CHECK(ledger.get_account(0).balance == 100);
        CHECK(ledger.get_account(42).balance == 0);
        CHECK(ledger.get_outcome(request_id).receipt ==
              domain::Receipt{request, domain::Status::applied, 1});
        CHECK(fs::file_size(directory / "ledger.wal") == size + 60U);
        ledger.close();
        if (passed) {
            break;
        }
    }
    CHECK(passed);
    CHECK(failures >= 2); // At least the receipt and account allocations.
}
} // namespace

int main() {
    allocation_failure_prewrite();
    std::cout << "serial prewrite allocation failure preserved READY and WAL\n";
}
