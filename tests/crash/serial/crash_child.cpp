#include <ledgerforge/engine/serial_ledger.hpp>
#include <ledgerforge/storage/recovery.hpp>
#include <ledgerforge/transport/response_codec.hpp>
#include <cstddef>
#include <filesystem>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#ifdef _WIN32
#include <cstdio>
#include <fcntl.h>
#include <io.h>
#endif

// These private friends exist only in this test executable. The native lock,
// actual WAL and complete semantic scanner are mandatory before adoption.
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
        auto result = std::unique_ptr<SerialLedger>(new SerialLedger);
        result->adopt_ready(std::move(journal), std::move(recovered.ledger));
        return result;
    }
};
}

namespace {
using namespace ledgerforge;
enum class Stage {
    before_write, header, payload, trailer, full_write, native_sync,
    published, before_response, after_response
};
constexpr std::pair<std::string_view, Stage> stages[] = {
    {"before_write", Stage::before_write}, {"header", Stage::header},
    {"payload", Stage::payload}, {"trailer", Stage::trailer},
    {"full_write", Stage::full_write}, {"native_sync", Stage::native_sync},
    {"published", Stage::published}, {"before_response", Stage::before_response},
    {"after_response", Stage::after_response}
};

[[noreturn]] void barrier(Stage stage) {
    for (const auto& entry : stages) {
        if (entry.second == stage) {
            std::cout << "BARRIER " << entry.first << '\n' << std::flush;
            if (!std::cout) throw std::runtime_error("control pipe failed");
            // Parent must keep stdin open and externally kill this paused
            // child. Any EOF or input is a fixture failure, never a successful
            // alternative to hard process termination.
            (void)std::cin.get();
            throw std::runtime_error("barrier unexpectedly released");
        }
    }
    throw std::runtime_error("unknown barrier");
}

class CrashFileOps final : public storage::FileOps {
public:
    CrashFileOps(storage::DurableFile&& file, Stage stage)
        : native_(std::move(file)), stage_(stage) {}
    void arm() { armed_ = true; }
    storage::ReadResult read_exact(std::uint64_t offset, std::span<std::byte> bytes) override {
        return native_.read_exact(offset, bytes);
    }
    void write_all(std::uint64_t offset, std::span<const std::byte> bytes) override {
        if (!armed_ || wrote_ || offset != 252 || bytes.size() != 76) {
            throw std::runtime_error("unexpected target WAL write");
        }
        if (stage_ == Stage::before_write) barrier(stage_);
        std::size_t prefix = 0;
        if (stage_ == Stage::header) prefix = 12;
        if (stage_ == Stage::payload) prefix = 40;
        if (stage_ == Stage::trailer) prefix = 72;
        if (prefix != 0) {
            // This is a genuine native partial record write; the call to
            // Journal is deliberately never returned as successful.
            native_.write_all(offset, bytes.first(prefix));
            barrier(stage_);
        }
        native_.write_all(offset, bytes);
        wrote_ = true;
        if (stage_ == Stage::full_write) barrier(stage_);
    }
    std::uint64_t size() const override { return native_.size(); }
    void truncate(std::uint64_t size) override {
        if (armed_) throw std::runtime_error("unexpected truncate after ready");
        native_.truncate(size);
    }
    void sync() override {
        if (armed_ && (!wrote_ || synced_)) throw std::runtime_error("unexpected target sync");
        native_.sync();
        if (armed_) {
            synced_ = true;
            if (stage_ == Stage::native_sync) barrier(stage_);
        }
    }
    void close() override { native_.close(); }
    [[nodiscard]] bool finished() const noexcept { return wrote_ && synced_; }
private:
    storage::NativeFileOps native_;
    Stage stage_;
    bool armed_ = false, wrote_ = false, synced_ = false;
};

template<class Char>
bool equals(std::basic_string_view<Char> value, std::string_view ascii) {
    if (value.size() != ascii.size()) return false;
    for (std::size_t n = 0; n < ascii.size(); ++n) {
        if (value[n] != static_cast<Char>(ascii[n])) return false;
    }
    return true;
}

template<class Char>
int run(int argc, Char** argv) {
    if (argc != 4) return 2;
    using View = std::basic_string_view<Char>;
    Stage stage{};
    bool found = false;
    for (const auto& entry : stages) {
        if (equals(View(argv[2]), entry.first)) { stage = entry.second; found = true; break; }
    }
    const bool rejected = equals(View(argv[3]), "rejected");
    if (!found || (!rejected && !equals(View(argv[3]), "applied"))) return 2;
#ifdef _WIN32
    if (_setmode(_fileno(stdin), _O_BINARY) == -1 || _setmode(_fileno(stdout), _O_BINARY) == -1) return 2;
#endif
    std::ios::sync_with_stdio(false);
    std::cin.tie(nullptr);
    try {
        const auto directory = std::filesystem::absolute(std::filesystem::path(argv[1]));
        auto lock = storage::LedgerLock::acquire(directory);
        auto wrapper = std::make_unique<CrashFileOps>(
            storage::DurableFile::open_existing(directory / "ledger.wal"), stage);
        auto* observer = wrapper.get();
        auto journal = storage::JournalTestAccess::make(std::move(lock), std::move(wrapper), directory);
        auto ledger = engine::SerialLedgerTestAccess::make(std::move(journal));
        const auto info = ledger->get_status();
        if (info.sequence != 3 || info.supply != 1000 ||
            ledger->get_account(7).balance != 100 || ledger->get_account(0).balance != 900) {
            throw std::runtime_error("unexpected initial ledger");
        }
        observer->arm();
        domain::RequestId request_id{};
        request_id.back() = std::byte{4};
        const domain::Mutation request{request_id, domain::Transfer{7, 0, rejected ? 200U : 5U}};
        const auto result = ledger->submit(request);
        if (!observer->finished() || result.sequence != 4 || result.replayed || result.needs_record ||
            result.status != (rejected ? domain::Status::insufficient_funds : domain::Status::applied)) {
            throw std::runtime_error("target did not reach actual terminal result");
        }
        // SerialLedger::submit already returned the committed publication.
        if (stage == Stage::published) barrier(stage);
        auto response = transport::encode_mutation_response(request_id, result);
        response.push_back('\n');
        if (stage == Stage::before_response) barrier(stage);
        std::cout.write(response.data(), static_cast<std::streamsize>(response.size()));
        std::cout.flush();
        if (!std::cout) throw std::runtime_error("acknowledgement pipe failed");
        if (stage == Stage::after_response) barrier(stage);
        throw std::runtime_error("requested barrier not reached");
    } catch (const std::exception& error) {
        std::cerr << "crash fixture failed: " << error.what() << '\n';
        return 1;
    }
}
} // namespace

#ifdef _WIN32
int wmain(int argc, wchar_t** argv) { return run(argc, argv); }
#else
int main(int argc, char** argv) { return run(argc, argv); }
#endif
