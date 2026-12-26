#include "ledgerforge/engine/serial_ledger.hpp"
#include <array>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <new>
#include <stdexcept>
#include <string>

namespace {
int fail_after = -1;
bool failed = false;
}
void* operator new(std::size_t n) {
    if (fail_after == 0) {
        fail_after = -1; // One shot: later jobs must continue normally.
        failed = true;
        throw std::bad_alloc{};
    }
    if (fail_after > 0) --fail_after;
    if (void* p = std::malloc(n == 0 ? 1 : n)) return p;
    throw std::bad_alloc{};
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }

using namespace ledgerforge::engine;
namespace d = ledgerforge::domain;
namespace fs = std::filesystem;
namespace {
void check(bool value, const char* text, int line) {
    if (!value) throw std::runtime_error(std::string("line ") + std::to_string(line) + ": " + text);
}
#define REQUIRE(expr) check(static_cast<bool>(expr), #expr, __LINE__)
class TempRoot {
public:
    TempRoot() {
        const auto token = std::chrono::steady_clock::now().time_since_epoch().count();
        for (int i = 0; i < 100; ++i) {
            auto dir = fs::temp_directory_path() /
                ("ledgerforge-group-allocation-" + std::to_string(token) + "-" + std::to_string(i));
            if (fs::create_directory(dir)) { root_ = std::move(dir); return; }
        }
        throw std::runtime_error("cannot create allocation test root");
    }
    ~TempRoot() noexcept { std::error_code ec; fs::remove_all(root_, ec); }
    TempRoot(const TempRoot&) = delete;
    TempRoot& operator=(const TempRoot&) = delete;
    fs::path next(int n) { return root_ / std::to_string(n); }
private:
    fs::path root_;
};
d::RequestId id(unsigned n) {
    d::RequestId x{};
    x[0] = static_cast<std::byte>(n);
    return x;
}
const d::Mutation account{id(1), d::CreateAccount{7}};
const d::Mutation fund{id(2), d::Transfer{0, 7, 100}};
const d::Mutation a{id(3), d::CreateAccount{8}};
const d::Mutation b{id(4), d::Transfer{7, 0, 3}};
const d::Mutation c{id(5), d::CreateAccount{9}};
const d::Mutation z{id(6), d::Transfer{7, 0, 4}};
const std::array jobs{a, a, b, b, c, c, z};
void expect(const d::Decision& actual, d::Status status, std::optional<d::CommitSeq> seq,
            bool replay = false) {
    REQUIRE(actual == (d::Decision{status, seq, replay, false}));
}
void exercise() {
    TempRoot root;
    std::array<unsigned, jobs.size()> failed_jobs{};
    bool completed = false;
    for (int position = 0; position < 80; ++position) {
        auto dir = root.next(position);
        auto init = SerialLedger::initialize(dir, 1000);
        auto& ledger = *init.ledger;
        expect(ledger.submit(account), d::Status::applied, 1);
        expect(ledger.submit(fund), d::Status::applied, 2);
        GroupResult result;
        failed = false;
        fail_after = position;
        try { result = ledger.submit_group(jobs); }
        catch (...) { fail_after = -1; throw; }
        fail_after = -1;
        REQUIRE(result.size() == jobs.size() && ledger.state() == SerialState::ready);
        std::optional<std::size_t> unavailable;
        std::array<std::optional<d::CommitSeq>, 4> receipts{};
        d::CommitSeq seq = 2;
        std::uintmax_t bytes = 40 + 60 + 76;
        // A single injected failure can occur on any fresh job. Repeated
        // IDs after the failure must become fresh, not replay unavailable.
        for (std::size_t i = 0; i < jobs.size(); ++i) {
            const auto key = static_cast<std::size_t>(std::to_integer<unsigned>(jobs[i].request_id[0]) - 3U);
            const auto& got = result.view()[i];
            if (got.status == d::Status::unavailable) {
                REQUIRE(failed && !unavailable && !receipts[key]);
                unavailable = i;
                ++failed_jobs[i];
                expect(got, d::Status::unavailable, {});
            } else if (receipts[key]) {
                expect(got, d::Status::applied, receipts[key], true);
            } else {
                ++seq;
                receipts[key] = seq;
                expect(got, d::Status::applied, seq);
                bytes += std::holds_alternative<d::CreateAccount>(jobs[i].payload) ? 60 : 76;
            }
        }
        REQUIRE(failed == unavailable.has_value());
        REQUIRE(ledger.get_status() == (d::LedgerInfo{1000, seq, 4, seq}));
        REQUIRE(ledger.get_account(8).balance == 0 && ledger.get_account(9).balance == 0);
        REQUIRE(ledger.get_account(7).balance == (receipts[3] ? 93 : 97));
        REQUIRE(ledger.get_account(0).balance == (receipts[3] ? 907 : 903));
        for (std::size_t i = 0; i < jobs.size(); ++i) {
            const auto key = static_cast<std::size_t>(std::to_integer<unsigned>(jobs[i].request_id[0]) - 3U);
            const auto got = ledger.get_outcome(jobs[i].request_id);
            REQUIRE(got.observed_seq == seq);
            if (receipts[key])
                REQUIRE(got.receipt == (d::Receipt{jobs[i], d::Status::applied, *receipts[key]}));
            else REQUIRE(!got.receipt);
        }
        REQUIRE(fs::file_size(dir / "ledger.wal") == bytes);
        ledger.close();
        auto native = SerialLedger::open_existing(dir);
        REQUIRE(native.ledger->get_status() == (d::LedgerInfo{1000, seq, 4, seq}));
        const auto retried = native.ledger->submit_group(jobs);
        // All except a previously failing last unique request are now replay.
        for (std::size_t i = 0; i < jobs.size(); ++i) {
            const auto key = static_cast<std::size_t>(std::to_integer<unsigned>(jobs[i].request_id[0]) - 3U);
            if (receipts[key]) expect(retried.view()[i], d::Status::applied, receipts[key], true);
            else { REQUIRE(i == jobs.size() - 1); expect(retried.view()[i], d::Status::applied, seq + 1); }
        }
        REQUIRE(native.ledger->get_status() == (d::LedgerInfo{1000, 6, 4, 6}));
        REQUIRE(native.ledger->get_account(7).balance == 93);
        native.ledger->close();
        REQUIRE(fs::file_size(dir / "ledger.wal") == 40 + 60 + 76 + 60 + 76 + 60 + 76);
        if (!failed) { completed = true; break; }
    }
    // Fail at first create, middle transfer after earlier staging, later
    // create after multiple staged records, and final transfer. Platform
    // allocation counts may differ; each of these jobs must be exercised.
    REQUIRE(completed && failed_jobs[0] >= 2 && failed_jobs[2] >= 1 &&
            failed_jobs[4] >= 2 && failed_jobs[6] >= 1);
    std::cout << "group allocation: one-shot failures preserve sequence and retry\n";
}
}
int main() {
    try { exercise(); return 0; }
    catch (const std::exception& e) { fail_after = -1; std::cerr << e.what() << '\n'; return 1; }
}
