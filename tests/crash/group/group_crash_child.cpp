#include <ledgerforge/engine/concurrent_ledger.hpp>
#include <ledgerforge/storage/recovery.hpp>
#include <ledgerforge/transport/response_codec.hpp>
#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <filesystem>
#include <future>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#ifdef _WIN32
#include <cstdio>
#include <fcntl.h>
#include <io.h>
#endif

// Private friends exist only in this test executable. Actual native lock,
// real file and successful full semantic replay precede serial adoption.
namespace ledgerforge::storage {
struct JournalTestAccess {
    static std::unique_ptr<Journal> make(LedgerLock&& lock,
        std::unique_ptr<FileOps> file, const std::filesystem::path& directory) {
        return std::unique_ptr<Journal>(new Journal(
            std::move(lock), std::move(file), {}, directory));
    }
};
}
namespace ledgerforge::engine {
struct SerialLedgerTestAccess {
    static std::unique_ptr<SerialLedger> make(std::unique_ptr<storage::Journal> journal) {
        auto recovered = storage::RecoveryScanner::recover(*journal);
        if (recovered.repaired_tail || journal->append_offset() != 176 ||
            journal->last_sequence() != 2 || recovered.ledger->info().sequence != 2 ||
            recovered.ledger->balance(0) != 900 || recovered.ledger->balance(7) != 100) {
            throw std::runtime_error("group crash fixture prior state mismatch");
        }
        auto result = std::unique_ptr<SerialLedger>(new SerialLedger);
        result->adopt_ready(std::move(journal), std::move(recovered.ledger));
        return result;
    }
};
}

namespace {
using namespace ledgerforge;
using namespace std::chrono_literals;
namespace d = domain;
namespace s = storage;
namespace e = engine;

enum class Point { before_write, prefix, full_write, native_sync, all_futures,
                   before_response, after_response };
struct Stage { std::string_view name; Point point; std::size_t cut; };
constexpr std::array stages{
    Stage{"before_write", Point::before_write, 0},
    Stage{"partial_header", Point::prefix, 1},
    Stage{"partial_first_payload", Point::prefix, 35},
    Stage{"partial_first_trailer", Point::prefix, 75},
    Stage{"first_complete", Point::prefix, 76},
    Stage{"partial_second_header", Point::prefix, 77},
    Stage{"partial_second_payload", Point::prefix, 120},
    Stage{"second_complete", Point::prefix, 152},
    Stage{"partial_third_header", Point::prefix, 153},
    Stage{"partial_third_trailer", Point::prefix, 211},
    Stage{"full_write", Point::full_write, 212},
    Stage{"native_sync", Point::native_sync, 212},
    Stage{"all_futures", Point::all_futures, 212},
    Stage{"before_response", Point::before_response, 212},
    Stage{"after_response", Point::after_response, 212},
};
constexpr std::uint64_t warmup_offset = 176;
constexpr std::uint64_t target_offset = 236;
constexpr std::size_t target_bytes = 212;

[[noreturn]] void barrier(const Stage& stage) {
    std::cout << "BARRIER " << stage.name << '\n' << std::flush;
    if (!std::cout) throw std::runtime_error("control pipe failed");
    // No graceful success. The parent must kill this live paused process.
    // Any input or EOF is a failure, even if the native bytes are complete.
    (void)std::cin.get();
    throw std::runtime_error("barrier unexpectedly released");
}

d::RequestId rid(unsigned key) {
    d::RequestId value{};
    value.back() = static_cast<std::byte>(key);
    return value;
}
const d::Mutation warmup{rid(3), d::CreateAccount{8}};
const d::Mutation applied{rid(4), d::Transfer{7, 0, 5}};
const d::Mutation rejected{rid(5), d::Transfer{7, 0, 200}};
const d::Mutation conflict{rid(5), d::Transfer{7, 0, 1}};
const d::Mutation created{rid(6), d::CreateAccount{9}};
const std::array requests{applied, rejected, applied, conflict, created};
const std::array expected{
    d::Decision{d::Status::applied, 4, false, false},
    d::Decision{d::Status::insufficient_funds, 5, false, false},
    d::Decision{d::Status::applied, 4, true, false},
    d::Decision{d::Status::id_conflict, 5, false, false},
    d::Decision{d::Status::applied, 6, false, false},
};

std::vector<std::byte> canonical(std::span<const s::WalRecord> records) {
    std::vector<std::byte> result;
    for (const auto& record : records) {
        const auto frame = s::encode_wal_frame(record);
        if (!frame.ok()) throw std::runtime_error("invalid control WAL record");
        const auto bytes = frame.frame.view();
        result.insert(result.end(), bytes.begin(), bytes.end());
    }
    return result;
}

// Test-only same-process warmup gate. All waits bounded; no sleeps. This
// is not the external crash point and must be released normally so that
// the warmup reaches real native sync and an actual terminal future.
class WarmupControl {
public:
    void before_sync() {
        std::unique_lock lock(mutex_);
        arrived_ = true;
        changed_.notify_all();
        if (!changed_.wait_for(lock, 10s, [this] { return release_; }))
            throw std::runtime_error("warmup sync gate timed out");
    }
    void wait_arrived() {
        std::unique_lock lock(mutex_);
        if (!changed_.wait_for(lock, 5s, [this] { return arrived_; }))
            throw std::runtime_error("warmup sync was not reached");
    }
    void release() {
        std::lock_guard lock(mutex_);
        release_ = true;
        changed_.notify_all();
    }
    void verify_warmup() {
        std::lock_guard lock(mutex_);
        verified_ = true;
        changed_.notify_all();
    }
    void wait_verified() {
        std::unique_lock lock(mutex_);
        if (!changed_.wait_for(lock, 10s, [this] { return verified_; }))
            throw std::runtime_error("actual warmup terminal response was not verified");
    }
private:
    std::mutex mutex_;
    std::condition_variable changed_;
    bool arrived_ = false, release_ = false, verified_ = false;
};

// Actual NativeFileOps decorator: the scanner is unarmed, then the worker
// must make exactly one warmup write/sync and one grouped write/sync. Prefix
// stages perform a genuine native short prefix write, never return it as
// success, and immediately wait to be killed. No synthetic WAL publication.
class CrashFileOps final : public s::FileOps {
public:
    CrashFileOps(s::DurableFile&& file, const Stage& stage, WarmupControl& control)
        : native_(std::move(file)), stage_(stage), control_(control) {
        const std::array a{s::WalRecord{3, s::WalCreate{rid(3), s::WalOutcome::applied, 8}}};
        const std::array b{
            s::WalRecord{4, s::WalTransfer{rid(4), s::WalOutcome::applied, 7, 0, 5}},
            s::WalRecord{5, s::WalTransfer{rid(5), s::WalOutcome::insufficient_funds, 7, 0, 200}},
            s::WalRecord{6, s::WalCreate{rid(6), s::WalOutcome::applied, 9}},
        };
        warmup_ = canonical(a);
        target_ = canonical(b);
        if (warmup_.size() != 60 || target_.size() != target_bytes)
            throw std::runtime_error("unexpected canonical control frame lengths");
    }
    void arm() { armed_ = true; }
    s::ReadResult read_exact(std::uint64_t offset, std::span<std::byte> bytes) override {
        return native_.read_exact(offset, bytes);
    }
    void write_all(std::uint64_t offset, std::span<const std::byte> bytes) override {
        if (!armed_) throw std::runtime_error("scanner unexpectedly wrote bytes");
        if (writes_ == 0) {
            if (syncs_ != 0 || offset != warmup_offset || bytes.size() != warmup_.size() ||
                !std::equal(bytes.begin(), bytes.end(), warmup_.begin()))
                throw std::runtime_error("unexpected actual warmup write shape");
            native_.write_all(offset, bytes);
            ++writes_;
            return;
        }
        if (writes_ != 1 || syncs_ != 1 || offset != target_offset ||
            bytes.size() != target_.size() || !std::equal(bytes.begin(), bytes.end(), target_.begin()))
            throw std::runtime_error("expected exactly one canonical grouped target write");
        control_.wait_verified();
        if (stage_.point == Point::before_write) barrier(stage_);
        if (stage_.point == Point::prefix) {
            native_.write_all(offset, bytes.first(stage_.cut));
            barrier(stage_);
        }
        native_.write_all(offset, bytes);
        ++writes_;
        if (stage_.point == Point::full_write) barrier(stage_);
    }
    std::uint64_t size() const override { return native_.size(); }
    void truncate(std::uint64_t size) override {
        if (armed_) throw std::runtime_error("unexpected truncate after ready");
        native_.truncate(size);
    }
    void sync() override {
        if (!armed_) { native_.sync(); return; }
        if (writes_ != syncs_ + 1 || writes_ > 2)
            throw std::runtime_error("unexpected group sync count");
        if (writes_ == 1) control_.before_sync();
        native_.sync();
        ++syncs_;
        if (syncs_ == 2 && stage_.point == Point::native_sync) barrier(stage_);
    }
    void close() override { native_.close(); }
    // Main reads only after receiving every target future, synchronized by
    // the real promise publication, with no more admitted writes.
    [[nodiscard]] bool finished() const noexcept { return writes_ == 2 && syncs_ == 2; }
private:
    s::NativeFileOps native_;
    const Stage& stage_;
    WarmupControl& control_;
    std::vector<std::byte> warmup_, target_;
    bool armed_ = false;
    unsigned writes_ = 0, syncs_ = 0;
};

std::future<e::Completion> admit(e::ConcurrentLedger& worker, const d::Mutation& m) {
    auto got = worker.try_submit(m);
    if (got.status != d::Status::ok || !got.result.valid())
        throw std::runtime_error("fixture admission failed");
    return std::move(got.result);
}
d::Decision get(std::future<e::Completion>& future, const d::Decision& expected_decision) {
    if (future.wait_for(10s) != std::future_status::ready)
        throw std::runtime_error("fixture completion timed out");
    auto result = future.get();
    if (result.kind != e::CompletionKind::response || !result.decision ||
        *result.decision != expected_decision) {
        throw std::runtime_error("fixture terminal decision mismatch");
    }
    return *result.decision;
}
void print_ack(const std::string& encoded) {
    std::cout.write(encoded.data(), static_cast<std::streamsize>(encoded.size()));
    std::cout << '\n' << std::flush;
    if (!std::cout) throw std::runtime_error("acknowledgement pipe failed");
}

template<class Char>
bool equals(std::basic_string_view<Char> value, std::string_view ascii) {
    if (value.size() != ascii.size()) return false;
    for (std::size_t n = 0; n < ascii.size(); ++n)
        if (value[n] != static_cast<Char>(ascii[n])) return false;
    return true;
}
template<class Char>
int run(int argc, Char** argv) {
    if (argc != 3 || std::basic_string_view<Char>(argv[1]).empty()) return 2;
    const auto selected = std::find_if(stages.begin(), stages.end(), [&](const Stage& candidate) {
        return equals(std::basic_string_view<Char>(argv[2]), candidate.name);
    });
    if (selected == stages.end()) return 2;
#ifdef _WIN32
    if (_setmode(_fileno(stdin), _O_BINARY) == -1 || _setmode(_fileno(stdout), _O_BINARY) == -1) return 2;
#endif
    std::ios::sync_with_stdio(false);
    std::cin.tie(nullptr);
    try {
        const auto directory = std::filesystem::canonical(std::filesystem::path(argv[1]));
        WarmupControl control;
        auto lock = s::LedgerLock::acquire(directory);
        auto wrapper = std::make_unique<CrashFileOps>(
            s::DurableFile::open_existing(directory / "ledger.wal"), *selected, control);
        auto* observer = wrapper.get();
        auto journal = s::JournalTestAccess::make(std::move(lock), std::move(wrapper), directory);
        auto serial = e::SerialLedgerTestAccess::make(std::move(journal));
        observer->arm();
        auto worker = e::ConcurrentLedger::start(std::move(serial),
            e::ConcurrentLimits{{5, 5, 6}, 5, 0ms});
        auto first = admit(*worker, warmup);
        control.wait_arrived();
        if (first.wait_for(0ms) != std::future_status::timeout)
            throw std::runtime_error("warmup acknowledged before actual sync");
        std::array<std::future<e::Completion>, requests.size()> target;
        for (std::size_t i = 0; i < requests.size(); ++i)
            target[i] = admit(*worker, requests[i]);
        if (worker->queue_stats() != e::QueueStats{5, 1, 6, true})
            throw std::runtime_error("target is not a deterministic five-job queued group");
        for (auto& f : target)
            if (f.wait_for(0ms) != std::future_status::timeout)
                throw std::runtime_error("target response before warmup sync");

        control.release();
        const auto warm = get(first, {d::Status::applied, 3, false, false});
        // Unchanged process helper accepts one expected acknowledgement line
        // before its marker. For after_response that line is the actual
        // selected target JSON response; every stage still verifies the
        // actual warmup future before allowing the target native write.
        if (selected->point != Point::after_response)
            print_ack(transport::encode_mutation_response(warmup.request_id, warm));
        control.verify_warmup();

        std::array<d::Decision, requests.size()> responses{};
        for (std::size_t i = 0; i < target.size(); ++i)
            responses[i] = get(target[i], expected[i]);
        if (!observer->finished() || worker->get_status().sequence != 6)
            throw std::runtime_error("actual target write/sync count or publication mismatch");
        if (selected->point == Point::all_futures) barrier(*selected);
        const auto encoded = transport::encode_mutation_response(applied.request_id, responses[0]);
        if (selected->point == Point::before_response) barrier(*selected);
        if (selected->point == Point::after_response) {
            print_ack(encoded); // one actual terminal response before the marker
            barrier(*selected);
        }
        throw std::runtime_error("requested group crash barrier not reached");
    } catch (const std::exception& error) {
        std::cerr << "group crash fixture failed: " << error.what() << '\n';
        return 1;
    }
}
} // namespace

#ifdef _WIN32
int wmain(int argc, wchar_t** argv) { return run(argc, argv); }
#else
int main(int argc, char** argv) { return run(argc, argv); }
#endif
