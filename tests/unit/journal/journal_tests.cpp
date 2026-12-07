#include "ledgerforge/storage/journal.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <iostream>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cerrno>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#ifdef __linux__
#include <signal.h>
#include <sys/resource.h>
#endif
#endif

namespace ledgerforge::storage {
// Test-only friend; never linked into the production library. Real recovery
// will own the RecoveryScanner friend and validate all semantic replay itself.
struct JournalTestAccess {
    static std::unique_ptr<Journal> make(const std::filesystem::path& directory,
                                          std::unique_ptr<FileOps> file,
                                          JournalLimits limits = {},
                                          Journal::DirectoryBarrier directory_barrier = sync_directory) {
        auto lock = LedgerLock::acquire(directory);
        return std::unique_ptr<Journal>(new Journal(std::move(lock), std::move(file), limits,
                                                    std::filesystem::canonical(directory),
                                                    std::move(directory_barrier)));
    }
    static void finish(Journal& journal, std::uint64_t scanned, std::uint64_t end,
                       std::uint64_t sequence, bool torn) {
        journal.finish_recovery(scanned, end, sequence, torn);
    }
};
} // namespace ledgerforge::storage

using namespace ledgerforge::storage;
namespace fs = std::filesystem;

namespace {

static_assert(!std::is_copy_constructible_v<Journal>);
static_assert(!std::is_move_constructible_v<Journal>);
constexpr std::uint64_t genesis_size = 40;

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
                        ("ledgerforge-journal-test-" + std::to_string(suffix) + "-" +
                         std::to_string(attempt));
            if (fs::create_directory(path)) {
                root_ = std::move(path);
                return;
            }
        }
        throw std::runtime_error("could not create isolated journal test root");
    }
    ~TestRoot() noexcept {
        // Exclusive, test-owned root only. No user/ledger paths are accepted.
        std::error_code ec;
        fs::remove_all(root_, ec);
    }
    TestRoot(const TestRoot&) = delete;
    TestRoot& operator=(const TestRoot&) = delete;
    [[nodiscard]] const fs::path& root() const noexcept { return root_; }
    [[nodiscard]] fs::path child(const char* name) const { return root_ / name; }

private:
    fs::path root_;
};

class CurrentDirectory {
public:
    explicit CurrentDirectory(const fs::path& path) : previous_(fs::current_path()) {
        fs::current_path(path);
    }
    ~CurrentDirectory() noexcept {
        std::error_code ec;
        fs::current_path(previous_, ec);
        if (ec) {
            std::terminate();
        }
    }
    CurrentDirectory(const CurrentDirectory&) = delete;
    CurrentDirectory& operator=(const CurrentDirectory&) = delete;

private:
    fs::path previous_;
};

WalRequestId id(unsigned number) {
    WalRequestId result{};
    result[0] = static_cast<std::byte>(number & 0xffU);
    result[1] = static_cast<std::byte>((number >> 8U) & 0xffU);
    return result;
}

WalRecord create(std::uint64_t sequence, unsigned request, std::uint64_t account = 1) {
    return {sequence, WalCreate{id(request), WalOutcome::applied, account}};
}

WalRecord transfer(std::uint64_t sequence, unsigned request) {
    return {sequence, WalTransfer{id(request), WalOutcome::applied, 0, 1, 7}};
}

std::vector<std::byte> encoded(const WalRecord& record) {
    const auto result = encode_wal_frame(record);
    check(result.ok(), "could not encode fixture");
    return {result.frame.view().begin(), result.frame.view().end()};
}

std::vector<std::byte> genesis_bytes() { return encoded({0, WalGenesis{100}}); }

void append_bytes(std::vector<std::byte>& bytes, const WalRecord& record) {
    const auto frame = encoded(record);
    bytes.insert(bytes.end(), frame.begin(), frame.end());
}

std::vector<std::byte> read_all(Journal& journal) {
    const auto size = journal.size();
    check(size < 1024U * 1024U, "test fixture too large");
    std::vector<std::byte> bytes(static_cast<std::size_t>(size));
    std::size_t offset = 0;
    while (offset < bytes.size()) {
        const auto count = std::min(wal_max_frame_size, bytes.size() - offset);
        const auto read = journal.read_exact(offset, std::span{bytes}.subspan(offset, count));
        check(read.bytes_read == count && !read.eof, "test fixture short read");
        offset += count;
    }
    return bytes;
}

constexpr int probe_ready_for_recovery = 0;
constexpr int probe_busy = 3;
constexpr int probe_error = 4;
int run_open_probe() {
    try {
        auto opened = Journal::open_existing(fs::current_path());
        return opened->state() == JournalState::recovery_required ? probe_ready_for_recovery
                                                                  : probe_error;
    } catch (const LedgerLockBusy&) {
        return probe_busy;
    } catch (const std::exception& error) {
        std::cerr << "child journal open error: " << error.what() << '\n';
        return probe_error;
    }
}

fs::path current_executable(const char* argv0) {
#ifdef _WIN32
    (void)argv0;
    std::vector<wchar_t> path(32768);
    const auto size = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
    check(size != 0 && size < path.size(), "GetModuleFileNameW");
    return fs::path(std::wstring(path.data(), size));
#else
    return fs::absolute(argv0);
#endif
}

int child_open_probe(const fs::path& executable, const fs::path& directory) {
#ifdef _WIN32
    const auto program = executable.native();
    auto command = L"\"" + program + L"\" --open-probe";
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(program.c_str(), command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                        nullptr, directory.c_str(), &startup, &process)) {
        throw std::system_error(static_cast<int>(GetLastError()), std::system_category(),
                                "CreateProcessW journal probe");
    }
    (void)CloseHandle(process.hThread);
    const auto wait = WaitForSingleObject(process.hProcess, 5000);
    if (wait != WAIT_OBJECT_0) {
        (void)TerminateProcess(process.hProcess, static_cast<UINT>(probe_error));
        (void)WaitForSingleObject(process.hProcess, 1000);
        (void)CloseHandle(process.hProcess);
        throw std::runtime_error("journal probe failed or timed out");
    }
    DWORD code{};
    const auto got = GetExitCodeProcess(process.hProcess, &code);
    (void)CloseHandle(process.hProcess);
    check(got != FALSE, "GetExitCodeProcess");
    return static_cast<int>(code);
#else
    const auto program = executable.native();
    const auto pid = ::fork();
    if (pid < 0) {
        throw std::system_error(errno, std::generic_category(), "fork journal probe");
    }
    if (pid == 0) {
        if (::chdir(directory.c_str()) != 0) {
            ::_exit(probe_error);
        }
        ::execl(program.c_str(), program.c_str(), "--open-probe", static_cast<char*>(nullptr));
        ::_exit(probe_error);
    }
    int status{};
    pid_t waited;
    do {
        waited = ::waitpid(pid, &status, 0);
    } while (waited < 0 && errno == EINTR);
    check(waited == pid && WIFEXITED(status), "journal probe child failed");
    return WEXITSTATUS(status);
#endif
}

#ifdef __linux__
// Only the test process's soft file-size limit changes. Restore it and signal
// handling on scope exit; the intentional partial file is at most 50 bytes.
class FileSizeLimit {
public:
    explicit FileSizeLimit(rlim_t bytes) {
        if (::getrlimit(RLIMIT_FSIZE, &original_) != 0) {
            throw std::system_error(errno, std::generic_category(), "getrlimit");
        }
        struct sigaction action{};
        action.sa_handler = SIG_IGN;
        if (::sigemptyset(&action.sa_mask) != 0 ||
            ::sigaction(SIGXFSZ, &action, &signal_) != 0) {
            throw std::system_error(errno, std::generic_category(), "sigaction");
        }
        auto limited = original_;
        limited.rlim_cur = bytes;
        if (::setrlimit(RLIMIT_FSIZE, &limited) != 0) {
            const auto code = errno;
            (void)::sigaction(SIGXFSZ, &signal_, nullptr);
            throw std::system_error(code, std::generic_category(), "setrlimit");
        }
    }
    ~FileSizeLimit() noexcept {
        const auto limit = ::setrlimit(RLIMIT_FSIZE, &original_);
        const auto signal = ::sigaction(SIGXFSZ, &signal_, nullptr);
        if (limit != 0 || signal != 0) {
            std::terminate();
        }
    }
    FileSizeLimit(const FileSizeLimit&) = delete;
    FileSizeLimit& operator=(const FileSizeLimit&) = delete;
private:
    struct rlimit original_{};
    struct sigaction signal_{};
};
#endif

void check_poisoned(Journal& journal) {
    check(journal.state() == JournalState::poisoned, "journal must fail closed");
    const std::array one{create(1, 1)};
    std::array<std::byte, 1> bytes{};
    expect_exception<std::logic_error>([&] { journal.append(one); }, "poisoned append allowed");
    expect_exception<std::logic_error>([&] { journal.sync(); }, "poisoned sync allowed");
    expect_exception<std::logic_error>([&] { (void)journal.size(); }, "poisoned size allowed");
    expect_exception<std::logic_error>(
        [&] { (void)journal.read_exact(0, bytes); }, "poisoned read allowed");
    expect_exception<std::logic_error>(
        [&] { (void)journal.append_offset(); }, "poisoned offset visible");
    expect_exception<std::logic_error>(
        [&] { (void)journal.last_sequence(); }, "poisoned sequence visible");
}

void lifecycle(const fs::path& executable) {
    TestRoot temp;
    const auto path = temp.child("ledger");
    expect_exception<std::invalid_argument>(
        [&] { (void)Journal::open_existing(path); }, "missing directory opened");
    check(!fs::exists(path), "open missing path created directory");
    expect_exception<std::invalid_argument>(
        [&] { (void)Journal::initialize(path, 0); }, "zero supply accepted");
    expect_exception<std::invalid_argument>(
        [&] { (void)Journal::initialize(path, wal_max_value + 1U); }, "out-of-range supply accepted");
    for (const auto limits : {JournalLimits{39, 64}, JournalLimits{wal_max_value + 1U, 64},
                              JournalLimits{1000, 0}, JournalLimits{1000, 65}}) {
        expect_exception<std::invalid_argument>(
            [&] { (void)Journal::initialize(path, 100, limits); }, "bad limit accepted");
    }
    check(!fs::exists(path), "invalid initialization had side effects");

    const auto bare = temp.child("bare");
    fs::create_directory(bare);
    expect_exception<std::invalid_argument>(
        [&] { (void)Journal::open_existing(bare); }, "empty abandoned directory opened");
    check(fs::is_empty(bare), "open existing created lock in empty directory");
    expect_exception<std::invalid_argument>(
        [&] { (void)Journal::initialize(bare, 100); }, "bare directory silently reinitialized");
    {
        auto lock = LedgerLock::acquire(bare);
        check(lock.owns_lock(), "abandoned lock fixture");
    }
    expect_exception<std::system_error>(
        [&] { (void)Journal::open_existing(bare); }, "missing WAL silently initialized");
    expect_exception<std::invalid_argument>(
        [&] { (void)Journal::initialize(bare, 100); }, "lock-only directory reinitialized");
    check(fs::exists(bare / "ledger.lock") && !fs::exists(bare / "ledger.wal"),
          "abandoned lock-only directory modified");

    // Relative directory name must sync the actual current parent, not an
    // empty path. Restore current directory before cleanup/child probing.
    std::unique_ptr<Journal> journal;
    {
        CurrentDirectory cwd(temp.root());
        auto initial = Journal::initialize("ledger", 100);
#ifdef _WIN32
        check(initial.ledger_directory_sync == DirectorySyncResult::unsupported_on_windows &&
                  initial.parent_directory_sync == DirectorySyncResult::unsupported_on_windows,
              "Windows metadata caveat missing");
#else
        check(initial.ledger_directory_sync == DirectorySyncResult::synced &&
                  initial.parent_directory_sync == DirectorySyncResult::synced,
              "directory and parent barriers missing");
#endif
        journal = std::move(initial.journal);
    }
    check(journal->state() == JournalState::ready && journal->append_offset() == genesis_size &&
              journal->last_sequence() == 0 && fs::is_regular_file(path / "ledger.lock"),
          "fresh genesis lifecycle");
    check(read_all(*journal) == genesis_bytes(), "initial genesis bytes differ from codec");
    expect_exception<std::invalid_argument>(
        [&] { (void)Journal::initialize(path, 200); }, "existing ledger reinitialized");
    expect_exception<LedgerLockBusy>(
        [&] { (void)Journal::open_existing(path); }, "second journal owner in same process");
    check(child_open_probe(executable, path) == probe_busy, "second process admitted");

    const std::array group{create(1, 1), transfer(2, 2)};
    journal->append(group);
    auto expected = genesis_bytes();
    append_bytes(expected, group[0]);
    append_bytes(expected, group[1]);
    check(journal->last_sequence() == 2 && journal->append_offset() == expected.size() &&
              read_all(*journal) == expected, "append exact bytes/physical position");
    journal->sync();
    journal->close();
    journal->close();
    check(journal->state() == JournalState::closed, "close not idempotent");
    expect_exception<std::logic_error>(
        [&] { journal->append(group); }, "closed journal append allowed");
    expect_exception<std::logic_error>([&] { journal->sync(); }, "closed journal sync allowed");
    std::array<std::byte, 1> closed_read{};
    expect_exception<std::logic_error>(
        [&] { (void)journal->read_exact(0, closed_read); }, "closed journal read allowed");
    check(child_open_probe(executable, path) == probe_ready_for_recovery,
          "close did not release ownership");
    expect_exception<JournalCapacityError>(
        [&] { (void)Journal::open_existing(path, JournalLimits{genesis_size, 64}); },
        "oversized WAL opened under tiny cap");
    check(fs::file_size(path / "ledger.wal") == expected.size(), "oversized open trimmed WAL");

    auto opened = Journal::open_existing(path);
    check(opened->state() == JournalState::recovery_required && read_all(*opened) == expected,
          "normal open must require recovery and preserve bytes");
    expect_exception<std::logic_error>([&] { opened->append(group); }, "append before recovery");
    expect_exception<std::logic_error>([&] { opened->sync(); }, "raw sync before recovery");
    expect_exception<std::logic_error>(
        [&] { (void)opened->append_offset(); }, "offset before recovery");
    expect_exception<std::logic_error>(
        [&] { (void)opened->last_sequence(); }, "sequence before recovery");

    // Fixture validates all known bytes above; this friend invocation does not
    // claim a general startup scanner exists yet.
    JournalTestAccess::finish(*opened, expected.size(), expected.size(), 2, false);
    check(opened->state() == JournalState::ready && opened->last_sequence() == 2,
          "verified recovery did not enable append");
    expect_exception<std::logic_error>(
        [&] { JournalTestAccess::finish(*opened, expected.size(), expected.size(), 2, false); },
        "repeated finish accepted");
    const std::array extra{create(3, 3, 2)};
    opened->append(extra);
    append_bytes(expected, extra[0]);
    opened->sync();
    check(read_all(*opened) == expected, "recovered append overwrote previous records");

#ifdef __linux__
    const auto failed = temp.child("failed-init");
    bool native_failure = false;
    {
        FileSizeLimit limit(0);
        try {
            (void)Journal::initialize(failed, 100);
        } catch (const std::system_error& error) {
            native_failure = error.code() == std::error_code(EFBIG, std::generic_category());
        }
    }
    check(native_failure && fs::is_directory(failed) && fs::is_regular_file(failed / "ledger.wal") &&
              fs::is_regular_file(failed / "ledger.lock") && fs::file_size(failed / "ledger.wal") == 0,
          "failed native init must preserve abandoned directory/bytes");
    expect_exception<std::invalid_argument>(
        [&] { (void)Journal::initialize(failed, 100); }, "failed init automatically recreated");
    auto abandoned = Journal::open_existing(failed);
    check(abandoned->state() == JournalState::recovery_required && abandoned->size() == 0,
          "abandoned malformed WAL opened as ready");
#endif
    // Simulate process-killed initialization after writing/syncing a complete
    // genesis but before either namespace barrier. Normal open must recover
    // this without recreating the directory and repeat both barriers.
    const auto interrupted = temp.child("complete-interrupted-init");
    fs::create_directory(interrupted);
    {
        auto lock = LedgerLock::acquire(interrupted);
        auto file = DurableFile::create_new(interrupted / "ledger.wal");
        const auto genesis = genesis_bytes();
        file.write_all(0, genesis);
        file.sync();
    }
    auto interrupted_open = Journal::open_existing(interrupted / ".");
    check(interrupted_open->state() == JournalState::recovery_required &&
              read_all(*interrupted_open) == genesis_bytes(),
          "interrupted complete genesis bypassed or changed recovery");
    JournalTestAccess::finish(*interrupted_open, 40, 40, 0, false);
    check(interrupted_open->state() == JournalState::ready &&
              interrupted_open->append_offset() == genesis_size,
          "complete interrupted init recovery did not enable append");
    std::cout << "lifecycle: exclusive init, directory barriers, abandoned/missing path, child lock, reopen/recovery gate OK\n";
}

void preflight() {
    TestRoot temp;
    auto initial = Journal::initialize(temp.child("limited"), 100, JournalLimits{100, 2});
    auto& journal = *initial.journal;
    auto unchanged = [&] {
        check(journal.state() == JournalState::ready && journal.append_offset() == genesis_size &&
                  journal.last_sequence() == 0 && read_all(journal) == genesis_bytes(),
              "failed preflight mutated journal");
    };
    expect_exception<std::invalid_argument>([&] { journal.append({}); }, "empty group accepted");
    unchanged();
    const std::array three{create(1, 1), create(2, 2), create(3, 3)};
    expect_exception<JournalCapacityError>([&] { journal.append(three); }, "group count cap ignored");
    unchanged();
    const std::array two{create(1, 1), create(2, 2)};
    expect_exception<JournalCapacityError>([&] { journal.append(two); }, "byte cap ignored");
    unchanged();
    const std::array duplicate{create(1, 1), create(2, 1)};
    expect_exception<std::invalid_argument>(
        [&] { journal.append(duplicate); }, "in-group duplicate accepted");
    unchanged();
    const std::array gap{create(1, 1), create(3, 2)};
    expect_exception<std::invalid_argument>([&] { journal.append(gap); }, "sequence gap accepted");
    unchanged();
    const std::array bad{create(1, 1), create(2, 0)};
    expect_exception<std::invalid_argument>([&] { journal.append(bad); }, "late invalid record accepted");
    unchanged();
    const std::array bad_genesis{WalRecord{1, WalGenesis{100}}};
    expect_exception<std::invalid_argument>(
        [&] { journal.append(bad_genesis); }, "genesis appended after init");
    unchanged();
    const std::array max_sequence{create(wal_max_value, 9)};
    expect_exception<std::invalid_argument>(
        [&] { journal.append(max_sequence); }, "far sequence accepted");
    unchanged();
    const std::array overflow_sequence{create(wal_max_value + 1U, 9)};
    expect_exception<std::invalid_argument>(
        [&] { journal.append(overflow_sequence); }, "overflow sequence accepted");
    unchanged();
    std::array<std::byte, wal_max_frame_size + 1> oversized{};
    expect_exception<std::out_of_range>(
        [&] { (void)journal.read_exact(0, oversized); }, "oversized read accepted");
    expect_exception<std::out_of_range>(
        [&] { (void)journal.read_exact(wal_max_value, std::span{oversized}.first(1)); },
        "invalid read offset accepted");
    unchanged();

    const std::array one{create(1, 1)};
    journal.append(one);
    check(journal.append_offset() == 100 && journal.last_sequence() == 1, "boundary cap append");
    std::array<std::byte, 1> eof{};
    const auto result = journal.read_exact(100, eof);
    check(result.bytes_read == 0 && result.eof, "real EOF at configured cap lost");
    const std::array additional{create(2, 2)};
    expect_exception<JournalCapacityError>(
        [&] { journal.append(additional); }, "full WAL accepted extra frame");
    check(journal.size() == 100 && journal.last_sequence() == 1, "full cap changed position");
    journal.sync();
    std::cout << "preflight: all invalid/oversized/mixed groups preserved exact WAL and positions; boundary EOF OK\n";
}

bool lock_is_busy(const fs::path& directory) noexcept {
    try {
        (void)LedgerLock::acquire(directory);
    } catch (const LedgerLockBusy&) {
        return true;
    } catch (...) {
    }
    return false;
}

enum class Event { size, read, write, truncate, sync, close, ledger_directory, parent_directory };
struct Script {
    fs::path directory;
    std::vector<std::byte> bytes = genesis_bytes();
    std::vector<Event> events;
    std::optional<std::size_t> write_failure_prefix;
    bool fail_size = false;
    bool fail_read = false;
    bool broken_read = false;
    bool fail_truncate = false;
    bool fail_sync = false;
    bool fail_close = false;
    bool close_saw_lock = false;
    bool destroy_saw_lock = false;
    std::vector<fs::path> namespace_paths;
    std::optional<std::size_t> fail_namespace_barrier;
};

class ScriptFile final : public FileOps {
public:
    explicit ScriptFile(Script& script) : script_(script) {}
    ~ScriptFile() noexcept override {
        script_.destroy_saw_lock = lock_is_busy(script_.directory);
        // No allocation in destructor; record destruction through the flag.
    }

    ReadResult read_exact(std::uint64_t offset, std::span<std::byte> out) override {
        script_.events.push_back(Event::read);
        if (script_.fail_read) {
            fail("script read");
        }
        if (script_.broken_read) {
            return {0, false};
        }
        if (out.empty()) {
            return {0, false};
        }
        if (offset >= script_.bytes.size()) {
            return {0, true};
        }
        const auto start = static_cast<std::size_t>(offset);
        const auto count = std::min(out.size(), script_.bytes.size() - start);
        std::copy_n(script_.bytes.begin() + static_cast<std::ptrdiff_t>(start), count, out.begin());
        return {count, count < out.size()};
    }

    void write_all(std::uint64_t offset, std::span<const std::byte> in) override {
        script_.events.push_back(Event::write);
        check(offset == script_.bytes.size(), "script write not at physical append end");
        auto count = in.size();
        if (script_.write_failure_prefix) {
            count = std::min(count, *script_.write_failure_prefix);
        }
        script_.bytes.insert(script_.bytes.end(), in.begin(),
                             in.begin() + static_cast<std::ptrdiff_t>(count));
        if (script_.write_failure_prefix) {
            fail("script partial write");
        }
    }

    std::uint64_t size() const override {
        script_.events.push_back(Event::size);
        if (script_.fail_size) {
            fail("script size");
        }
        return script_.bytes.size();
    }

    void truncate(std::uint64_t size) override {
        script_.events.push_back(Event::truncate);
        check(size <= script_.bytes.size(), "script truncate must shrink");
        script_.bytes.resize(static_cast<std::size_t>(size));
        if (script_.fail_truncate) {
            fail("script uncertain truncate");
        }
    }

    void sync() override {
        script_.events.push_back(Event::sync);
        if (script_.fail_sync) {
            fail("script sync");
        }
    }

    void close() override {
        script_.events.push_back(Event::close);
        script_.close_saw_lock = lock_is_busy(script_.directory);
        if (script_.fail_close) {
            fail("script close");
        }
    }

private:
    [[noreturn]] static void fail(const char* text) {
        throw std::system_error(std::make_error_code(std::errc::io_error), text);
    }
    Script& script_;
};

std::unique_ptr<Journal> fake_journal(Script& script, const TestRoot& temp,
                                      const char* name, JournalLimits limits = {}) {
    script.directory = temp.child(name);
    fs::create_directory(script.directory);
    script.directory = fs::canonical(script.directory);
    // Owned test callback captures an external Script that outlives Journal.
    // Production always calls native sync_directory. Here record exact paths
    // and order, optionally throw on the first or second metadata barrier.
    auto barrier = [&script](const fs::path& path) {
        const auto ledger = path == script.directory;
        check(ledger || path == script.directory.parent_path(), "unexpected metadata barrier path");
        script.events.push_back(ledger ? Event::ledger_directory : Event::parent_directory);
        script.namespace_paths.push_back(path);
        if (script.fail_namespace_barrier &&
            script.namespace_paths.size() == *script.fail_namespace_barrier) {
            throw std::system_error(std::make_error_code(std::errc::io_error),
                                    "script namespace sync");
        }
        return sync_directory(path);
    };
    return JournalTestAccess::make(script.directory, std::make_unique<ScriptFile>(script),
                                   limits, std::move(barrier));
}

void recovery() {
    TestRoot temp;
    Script clean;
    auto journal = fake_journal(clean, temp, "clean");
    JournalTestAccess::finish(*journal, genesis_size, genesis_size, 0, false);
    check(journal->state() == JournalState::ready &&
              clean.events == std::vector<Event>{Event::size, Event::sync,
                                                  Event::ledger_directory, Event::parent_directory} &&
              clean.namespace_paths == std::vector<fs::path>{clean.directory, clean.directory.parent_path()},
          "clean recovery must sync before ready");
    clean.events.clear();
    const std::array one{create(1, 1)};
    journal->append(one);
    check(clean.events == std::vector<Event>{Event::size, Event::write} &&
              journal->last_sequence() == 1 && journal->append_offset() == 100,
          "append must not sync or claim commit");
    journal->sync();
    check(clean.events.back() == Event::sync, "explicit sync not forwarded");
    journal->close();
    check(clean.close_saw_lock && clean.destroy_saw_lock && !lock_is_busy(clean.directory),
          "file close/destruction must precede lock release");

    Script torn;
    const auto frame = encoded(create(1, 1));
    torn.bytes.insert(torn.bytes.end(), frame.begin(), frame.begin() + 10);
    auto repaired = fake_journal(torn, temp, "torn");
    JournalTestAccess::finish(*repaired, genesis_size + 10, genesis_size, 0, true);
    check(torn.events == std::vector<Event>{Event::size, Event::truncate, Event::sync,
                                                Event::ledger_directory, Event::parent_directory} &&
              torn.bytes == genesis_bytes() && repaired->state() == JournalState::ready &&
              repaired->append_offset() == genesis_size,
          "verified torn recovery did not truncate then sync");
    repaired.reset();
    check(torn.destroy_saw_lock && !lock_is_busy(torn.directory), "destructor release order");

    struct BadProof {
        std::uint64_t scanned, end, seq;
        bool torn;
    };
    const std::array bad{
        BadProof{40, 40, 0, true},           // empty torn tail
        BadProof{40, 39, 0, false},          // incomplete genesis
        BadProof{50, 40, 0, false},          // clean proof with tail
        BadProof{100, 100, 0, false},        // seq 0 with extra records
        BadProof{40, 40, wal_max_value, false}, // impossible large sequence
        BadProof{40, 40, wal_max_value + 1U, false},
        BadProof{296, 40, 0, true},          // oversized tail
        BadProof{39, 40, 0, true},           // valid end after physical end
    };
    for (std::size_t i = 0; i < bad.size(); ++i) {
        Script invalid;
        auto candidate = fake_journal(invalid, temp, ("bad-" + std::to_string(i)).c_str());
        const auto& proof = bad[i];
        expect_exception<std::invalid_argument>(
            [&] { JournalTestAccess::finish(*candidate, proof.scanned, proof.end, proof.seq, proof.torn); },
            "invalid recovery proof accepted");
        check_poisoned(*candidate);
        check(invalid.events.empty() && invalid.bytes == genesis_bytes(), "invalid proof performed I/O");
    }
    Script changed;
    auto mismatch = fake_journal(changed, temp, "changed");
    expect_exception<std::runtime_error>(
        [&] { JournalTestAccess::finish(*mismatch, 41, 40, 0, true); },
        "physical size mismatch accepted");
    check_poisoned(*mismatch);
    check(changed.events == std::vector<Event>{Event::size}, "size mismatch truncated or synced");
    for (const std::size_t barrier : {1U, 2U}) {
        Script namespace_failure;
        const auto name = "metadata-failure-" + std::to_string(barrier);
        auto namespace_journal = fake_journal(namespace_failure, temp, name.c_str());
        namespace_failure.fail_namespace_barrier = barrier;
        expect_exception<std::system_error>(
            [&] { JournalTestAccess::finish(*namespace_journal, 40, 40, 0, false); },
            "recovery served after failed namespace barrier");
        check_poisoned(*namespace_journal);
        const auto expected = barrier == 1
            ? std::vector<Event>{Event::size, Event::sync, Event::ledger_directory}
            : std::vector<Event>{Event::size, Event::sync, Event::ledger_directory, Event::parent_directory};
        check(namespace_failure.events == expected, "file sync must precede ordered metadata barriers");
        const auto expected_paths = barrier == 1
            ? std::vector<fs::path>{namespace_failure.directory}
            : std::vector<fs::path>{namespace_failure.directory, namespace_failure.directory.parent_path()};
        check(namespace_failure.namespace_paths == expected_paths, "incorrect metadata barrier paths");
        namespace_journal->close();
        check(namespace_failure.close_saw_lock && namespace_failure.destroy_saw_lock,
              "namespace-failure close order");
    }
    std::cout << "recovery: clean/torn file+metadata sync barrier, invalid proof and size mismatch fail closed; close order OK\n";
}

void faults() {
    TestRoot temp;

    // Preflight must not even perform file I/O before validating whole group.
    Script pre;
    auto pre_journal = fake_journal(pre, temp, "pre", JournalLimits{100, 2});
    JournalTestAccess::finish(*pre_journal, 40, 40, 0, false);
    pre.events.clear();
    const std::array two{create(1, 1), create(2, 2)};
    expect_exception<JournalCapacityError>(
        [&] { pre_journal->append(two); }, "group byte cap ignored");
    const std::array late_invalid{create(1, 1), create(2, 0)};
    expect_exception<std::invalid_argument>(
        [&] { pre_journal->append(late_invalid); }, "late invalid record accepted");
    check(pre.events.empty() && pre.bytes == genesis_bytes() &&
              pre_journal->append_offset() == 40 && pre_journal->last_sequence() == 0,
          "preflight touched file or logical positions");

    Script partial;
    auto failed = fake_journal(partial, temp, "partial");
    JournalTestAccess::finish(*failed, 40, 40, 0, false);
    partial.events.clear();
    partial.write_failure_prefix = 17;
    const std::array one{create(1, 1)};
    expect_exception<std::system_error>(
        [&] { failed->append(one); }, "partial write reported success");
    check(partial.bytes.size() == 57 && partial.events == std::vector<Event>{Event::size, Event::write},
          "uncertain partial write was rolled back or synced");
    check_poisoned(*failed);
    partial.fail_close = true;
    expect_exception<std::system_error>([&] { failed->close(); }, "close failure swallowed");
    check(failed->state() == JournalState::closed && partial.close_saw_lock &&
              partial.destroy_saw_lock && !lock_is_busy(partial.directory),
          "close failure did not release file before lock");
    failed->close();

    for (const auto fault : {Event::size, Event::read, Event::sync, Event::write}) {
        Script script;
        const auto name = "ready-" + std::to_string(static_cast<int>(fault));
        auto target = fake_journal(script, temp, name.c_str());
        JournalTestAccess::finish(*target, 40, 40, 0, false);
        script.events.clear();
        script.fail_size = fault == Event::size;
        script.fail_read = fault == Event::read;
        script.fail_sync = fault == Event::sync;
        if (fault == Event::write) {
            // Simulate external physical size divergence. Append must fail
            // closed before writing at a stale offset.
            script.bytes.push_back(std::byte{1});
            expect_exception<std::runtime_error>(
                [&] { target->append(one); }, "stale append offset accepted");
            check(script.events == std::vector<Event>{Event::size}, "stale append wrote bytes");
        } else if (fault == Event::size) {
            expect_exception<std::system_error>(
                [&] { (void)target->size(); }, "size error swallowed");
        } else if (fault == Event::read) {
            std::array<std::byte, 1> data{};
            expect_exception<std::system_error>(
                [&] { (void)target->read_exact(0, data); }, "read error masqueraded as EOF");
        } else {
            target->append(one);
            expect_exception<std::system_error>([&] { target->sync(); }, "sync failure swallowed");
            check(script.bytes.size() == 100, "sync failure rolled back written bytes");
        }
        check_poisoned(*target);
    }

    for (const bool truncate_failure : {false, true}) {
        Script script;
        script.bytes.resize(50);
        auto target = fake_journal(script, temp, truncate_failure ? "truncate" : "sync-after-truncate");
        script.fail_truncate = truncate_failure;
        script.fail_sync = !truncate_failure;
        expect_exception<std::system_error>(
            [&] { JournalTestAccess::finish(*target, 50, 40, 0, true); },
            "recovery truncate/sync error swallowed");
        check_poisoned(*target);
        check(script.events == (truncate_failure ? std::vector<Event>{Event::size, Event::truncate}
                                                 : std::vector<Event>{Event::size, Event::truncate, Event::sync}),
              "incorrect failed recovery I/O sequence");
    }
    Script clean_sync;
    auto target = fake_journal(clean_sync, temp, "clean-sync");
    clean_sync.fail_sync = true;
    expect_exception<std::system_error>(
        [&] { JournalTestAccess::finish(*target, 40, 40, 0, false); },
        "clean recovery sync failure swallowed");
    check_poisoned(*target);

    Script broken;
    auto broken_journal = fake_journal(broken, temp, "broken-read");
    broken.broken_read = true;
    std::array<std::byte, 1> bytes{};
    expect_exception<std::runtime_error>(
        [&] { (void)broken_journal->read_exact(0, bytes); },
        "invalid exact-read result accepted");
    check_poisoned(*broken_journal);

#ifdef __linux__
    const auto native_dir = temp.child("native-partial");
    auto native = Journal::initialize(native_dir, 100);
    bool native_failure = false;
    {
        FileSizeLimit limit(50); // genesis(40) + ten bytes of first mutation
        try {
            native.journal->append(one);
        } catch (const std::system_error& error) {
            native_failure = error.code() == std::error_code(EFBIG, std::generic_category());
        }
    }
    check(native_failure, "native pwrite partial failure did not propagate");
    check_poisoned(*native.journal);
    native.journal->close();
    check(fs::file_size(native_dir / "ledger.wal") == 50, "native partial prefix not retained");
    auto reopened = Journal::open_existing(native_dir);
    const auto persisted = read_all(*reopened);
    auto expected = genesis_bytes();
    const auto first = encoded(one[0]);
    expected.insert(expected.end(), first.begin(), first.begin() + 10);
    check(reopened->state() == JournalState::recovery_required && persisted == expected,
          "native abandoned prefix lost or silently accepted");
#endif
    std::cout << "faults: zero-I/O preflight, partial native/script writes, read/size/sync/truncate/close failures poison or close safely\n";
}

} // namespace

int main(int argc, char** argv) {
    try {
        const std::string_view selected = argc == 2 ? std::string_view(argv[1]) : "all";
        if (selected == "--open-probe") {
            return run_open_probe();
        }
        if (selected == "all" || selected == "lifecycle") {
            lifecycle(current_executable(argv[0]));
        }
        if (selected == "all" || selected == "preflight") {
            preflight();
        }
        if (selected == "all" || selected == "recovery") {
            recovery();
        }
        if (selected == "all" || selected == "faults") {
            faults();
        }
        check(selected == "all" || selected == "lifecycle" || selected == "preflight" ||
                  selected == "recovery" || selected == "faults", "unknown journal test name");
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "journal tests failed: " << error.what() << '\n';
        return 1;
    }
}
