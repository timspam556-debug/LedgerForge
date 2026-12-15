#include <ledgerforge/engine/serial_ledger.hpp>
#include <ledgerforge/storage/recovery.hpp>
#include <ledgerforge/transport/response_codec.hpp>
#include <cstddef>
#include <filesystem>
#include <iostream>
#include <memory>
#include <optional>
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
    static std::unique_ptr<SerialLedger> make(std::unique_ptr<storage::Journal> journal,
        const domain::Mutation& request, domain::CommitSeq prior, std::uint64_t offset,
        domain::Status expected) {
        auto recovered = storage::RecoveryScanner::recover(*journal);
        if (recovered.repaired_tail || journal->append_offset() != offset ||
            journal->last_sequence() != prior || recovered.ledger->info().sequence != prior) {
            throw std::runtime_error("random fixture prior offset/sequence mismatch");
        }
        const auto prepared = recovered.ledger->prepare(request);
        if (!prepared.decision.needs_record || prepared.decision.replayed ||
            prepared.decision.status != expected || prepared.decision.sequence != prior + 1 ||
            recovered.ledger->outcome(request.request_id)) {
            throw std::runtime_error("random fixture target not fresh expected decision");
        }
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
    CrashFileOps(storage::DurableFile&& file, Stage stage, std::uint64_t offset, std::size_t cut)
        : native_(std::move(file)), stage_(stage), offset_(offset), cut_(cut) {}
    void arm() { armed_ = true; }
    storage::ReadResult read_exact(std::uint64_t offset, std::span<std::byte> bytes) override {
        return native_.read_exact(offset, bytes);
    }
    void write_all(std::uint64_t offset, std::span<const std::byte> bytes) override {
        if (!armed_ || wrote_ || offset != offset_ || bytes.size() != 76) {
            throw std::runtime_error("unexpected target WAL write");
        }
        if (stage_ == Stage::before_write) barrier(stage_);
        if (stage_ == Stage::header || stage_ == Stage::payload || stage_ == Stage::trailer) {
            // Actual native seeded prefix write; never return it as success.
            native_.write_all(offset, bytes.first(cut_));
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
    std::uint64_t offset_;
    std::size_t cut_;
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
std::optional<std::string> ascii(std::basic_string_view<Char> value) {
    if (value.empty() || value.size() > 32) return std::nullopt;
    std::string result;
    for (Char c : value) {
        if (static_cast<unsigned long long>(c) > 127) return std::nullopt;
        result.push_back(static_cast<char>(c));
    }
    return result;
}

template<class Char>
int run(int argc, Char** argv) {
    // dir, stage, cut, prior seq, offset, ID, from, to, amount, outcome.
    if (argc != 11) return 2;
    using View = std::basic_string_view<Char>;
    Stage stage{};
    bool found = false;
    for (const auto& entry : stages) {
        if (equals(View(argv[2]), entry.first)) { stage = entry.second; found = true; break; }
    }
    const bool rejected = equals(View(argv[10]), "INSUFFICIENT_FUNDS");
    if (!found || (!rejected && !equals(View(argv[10]), "APPLIED"))) return 2;
    const auto parse = [&](int index) -> std::optional<std::uint64_t> {
        const auto raw = ascii(View(argv[index]));
        return raw ? domain::parse_decimal(*raw) : std::nullopt;
    };
    const auto cut = parse(3), prior = parse(4), offset = parse(5);
    const auto id_text = ascii(View(argv[6]));
    const auto id = id_text ? domain::parse_request_id(*id_text) : std::nullopt;
    const auto from = parse(7), to = parse(8), amount = parse(9);
    if (!cut || !prior || !offset || !id || !from || !to || !amount ||
        *prior == 0 || *prior >= domain::max_value || *offset < 40 ||
        *offset > domain::max_value - 76 || *from == *to || *amount == 0 ||
        View(argv[1]).empty()) return 2;
    const bool valid_cut =
        stage == Stage::before_write ? *cut == 0 :
        stage == Stage::header ? *cut >= 1 && *cut < 24 :
        stage == Stage::payload ? *cut > 24 && *cut < 68 :
        stage == Stage::trailer ? *cut > 68 && *cut < 76 :
        *cut == 76;
    if (!valid_cut) return 2;
    const auto expected = rejected ? domain::Status::insufficient_funds : domain::Status::applied;
    const domain::Mutation request{*id, domain::Transfer{*from, *to, *amount}};
#ifdef _WIN32
    if (_setmode(_fileno(stdin), _O_BINARY) == -1 || _setmode(_fileno(stdout), _O_BINARY) == -1) return 2;
#endif
    std::ios::sync_with_stdio(false);
    std::cin.tie(nullptr);
    try {
        const auto directory = std::filesystem::absolute(std::filesystem::path(argv[1]));
        auto lock = storage::LedgerLock::acquire(directory);
        auto wrapper = std::make_unique<CrashFileOps>(
            storage::DurableFile::open_existing(directory / "ledger.wal"), stage, *offset, static_cast<std::size_t>(*cut));
        auto* observer = wrapper.get();
        auto journal = storage::JournalTestAccess::make(std::move(lock), std::move(wrapper), directory);
        auto ledger = engine::SerialLedgerTestAccess::make(std::move(journal), request, *prior, *offset, expected);
        observer->arm();
        const auto result = ledger->submit(request);
        if (!observer->finished() || result.sequence != *prior + 1 || result.replayed ||
            result.needs_record || result.status != expected) {
            throw std::runtime_error("random target did not reach actual terminal result");
        }
        // SerialLedger::submit already returned the committed publication.
        if (stage == Stage::published) barrier(stage);
        auto response = transport::encode_mutation_response(*id, result);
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
