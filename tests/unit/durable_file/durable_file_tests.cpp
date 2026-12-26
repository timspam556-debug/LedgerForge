#include "ledgerforge/storage/durable_file.hpp"
#include "ledgerforge/storage/ledger_lock.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <iostream>
#include <limits>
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
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

using ledgerforge::storage::DirectorySyncResult;
using ledgerforge::storage::DurableFile;
using ledgerforge::storage::LedgerLock;
using ledgerforge::storage::LedgerLockBusy;
using ledgerforge::storage::sync_directory;
namespace fs = std::filesystem;

namespace {

static_assert(!std::is_copy_constructible_v<DurableFile>);
static_assert(!std::is_copy_assignable_v<DurableFile>);
static_assert(std::is_nothrow_move_constructible_v<DurableFile>);
static_assert(std::is_nothrow_move_assignable_v<DurableFile>);
static_assert(!std::is_copy_constructible_v<LedgerLock>);
static_assert(!std::is_copy_assignable_v<LedgerLock>);
static_assert(std::is_nothrow_move_constructible_v<LedgerLock>);
static_assert(std::is_nothrow_move_assignable_v<LedgerLock>);

constexpr auto max_offset = static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());

void check(bool condition, std::string_view message) {
    // Assertions must remain active in Release.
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

class TestDirectory {
public:
    TestDirectory() {
#ifdef _WIN32
        const auto pid = GetCurrentProcessId();
#else
        const auto pid = ::getpid();
#endif
        const auto clock = std::chrono::steady_clock::now().time_since_epoch().count();
        const auto parent = fs::temp_directory_path();
        for (int attempt = 0; attempt < 100; ++attempt) {
            auto candidate = parent / ("ledgerforge-durable-file-" + std::to_string(pid) + "-" +
                                       std::to_string(clock) + "-" + std::to_string(attempt));
            const auto directory = candidate / fs::path(u8"ledger-\u0434\u0430\u043d\u043d\u044b\u0435-\u6d4b\u8bd5");
            const auto other = candidate / "other";
            if (fs::create_directory(candidate)) {
                root_ = std::move(candidate);
                directory_ = directory;
                other_ = other;
                try {
                    fs::create_directory(directory_);
                    fs::create_directory(other_);
                } catch (...) {
                    cleanup();
                    throw;
                }
                return;
            }
        }
        throw std::runtime_error("could not create unique test directory");
    }
    ~TestDirectory() noexcept { cleanup(); }
    TestDirectory(const TestDirectory&) = delete;
    TestDirectory& operator=(const TestDirectory&) = delete;

    [[nodiscard]] const fs::path& root() const noexcept { return root_; }
    [[nodiscard]] const fs::path& ledger() const noexcept { return directory_; }
    [[nodiscard]] const fs::path& other() const noexcept { return other_; }

private:
    void cleanup() noexcept {
        // Remove only specific test-owned files and empty test-created directories.
        std::error_code ec;
        for (const auto& file : {"ledger.lock", "ledger.wal", "second.wal", "link.wal", "fifo"}) {
            fs::remove(directory_ / file, ec);
        }
        fs::remove(other_ / "ledger.lock", ec);
        fs::remove(other_, ec);
        fs::remove(directory_, ec);
        fs::remove(root_, ec);
    }
    fs::path root_;
    fs::path directory_;
    fs::path other_;
};

void test_file(const TestDirectory& temp) {
    const auto path = temp.ledger() / "ledger.wal";
    expect_exception<std::system_error>(
        [&] { (void)DurableFile::open_existing(path); }, "open_existing created missing WAL");
    check(!fs::exists(path), "open_existing must not create");

    auto file = DurableFile::create_new(path);
    check(file.is_open() && file.size() == 0, "exclusive create should start empty");
    std::array<std::byte, 3> buffer{};
    const auto empty = file.read_exact(0, buffer);
    check(empty.bytes_read == 0 && empty.eof, "empty file must return proven EOF");

    constexpr std::size_t length = 1024U * 1024U + 17U; // crosses native chunk boundary
    std::vector<std::byte> written(length);
    for (std::size_t i = 0; i < written.size(); ++i) {
        written[i] = static_cast<std::byte>(i % 251U);
    }
    file.write_all(0, written);
    file.sync();
    check(file.size() == length, "write_all size");

    std::vector<std::byte> read(length + 5U, std::byte{0xff});
    const auto partial = file.read_exact(0, read);
    check(partial.bytes_read == length && partial.eof, "partial read must report bytes and EOF");
    check(std::equal(written.begin(), written.end(), read.begin()), "read/write bytes differ");
    check(std::all_of(read.begin() + static_cast<std::ptrdiff_t>(length), read.end(),
                      [](std::byte byte) { return byte == std::byte{0xff}; }),
          "EOF read wrote to bytes outside completed prefix");

    const auto exact = file.read_exact(0, std::span{read}.first(length));
    check(exact.bytes_read == length && !exact.eof, "exact read ending at EOF is complete");
    check(std::equal(written.begin(), written.end(), read.begin()), "exact read differs");
    const auto past_end = file.read_exact(length + 10U, buffer);
    check(past_end.bytes_read == 0 && past_end.eof, "read past end must prove EOF");
    const auto zero = file.read_exact(max_offset, std::span<std::byte>{});
    check(zero.bytes_read == 0 && !zero.eof, "zero-length read must be complete");

    const std::array replacement{std::byte{0xde}, std::byte{0xad}};
    file.write_all(3, replacement);
    check(file.size() == length, "overwrite should not extend file");
    auto replaced = std::span{buffer}.first(2);
    const auto offset_read = file.read_exact(3, replaced);
    check(offset_read.bytes_read == replacement.size() && !offset_read.eof &&
              std::equal(replacement.begin(), replacement.end(), replaced.begin()),
          "absolute offset write/read");

    expect_exception<std::out_of_range>(
        [&] { (void)file.read_exact(max_offset, buffer); }, "checked read range");
    expect_exception<std::out_of_range>(
        [&] { file.write_all(max_offset, replacement); }, "checked write range");
    expect_exception<std::out_of_range>(
        [&] { file.truncate(max_offset + 1U); }, "checked truncate range");
    file.write_all(max_offset, std::span<const std::byte>{});
    check(file.size() == length, "zero-length/invalid writes changed file size");

    file.truncate(5);
    file.sync();
    check(file.size() == 5, "truncate size");
    const auto short_read = file.read_exact(3, buffer);
    check(short_read.bytes_read == 2 && short_read.eof, "truncated file EOF boundary");

    auto moved = std::move(file);
    check(!file.is_open() && moved.is_open(), "move ownership");
    expect_exception<std::logic_error>(
        [&] { (void)file.read_exact(0, buffer); }, "closed read must not masquerade as EOF");
    expect_exception<std::logic_error>([&] { file.sync(); }, "closed sync must fail");
    expect_exception<std::logic_error>([&] { (void)file.size(); }, "closed size must fail");
    expect_exception<std::logic_error>([&] { file.write_all(0, replacement); }, "closed write must fail");
    expect_exception<std::logic_error>([&] { file.truncate(0); }, "closed truncate must fail");

    auto other = DurableFile::create_new(temp.ledger() / "second.wal");
    other = std::move(moved);
    check(!moved.is_open() && other.is_open() && other.size() == 5, "move assignment ownership");
    other.close();
    other.close(); // idempotent
    check(!other.is_open(), "explicit close");
    auto reopened_other = DurableFile::open_existing(temp.ledger() / "second.wal");
    check(reopened_other.is_open(), "move assignment leaked old handle");

    expect_exception<std::system_error>(
        [&] { (void)DurableFile::create_new(path); }, "exclusive create attempted to overwrite");
    auto reopened = DurableFile::open_existing(path);
    check(reopened.size() == 5, "create_new must preserve existing bytes");
    std::array<std::byte, 5> prefix{};
    const auto prefix_result = reopened.read_exact(0, prefix);
    check(prefix_result.bytes_read == prefix.size() && !prefix_result.eof &&
              prefix[0] == written[0] && prefix[1] == written[1] && prefix[2] == written[2] &&
              prefix[3] == replacement[0] && prefix[4] == replacement[1],
          "reopen should preserve data");
    std::cout << "file: exact/partial EOF, checked offsets, chunk IO, truncate/sync, move/close/reopen OK\n";
}

void test_paths(const TestDirectory& temp) {
    expect_exception<std::system_error>(
        [&] { (void)DurableFile::open_existing(temp.ledger()); }, "directory accepted as regular file");
    expect_exception<std::system_error>(
        [&] { (void)sync_directory(temp.ledger() / "ledger.wal"); }, "file accepted as directory");
    expect_exception<std::system_error>(
        [&] { (void)sync_directory(temp.ledger() / "missing"); }, "missing directory accepted");
    expect_exception<std::system_error>(
        [&] { (void)LedgerLock::acquire(temp.ledger() / "missing"); }, "lock created missing directory");
    check(!fs::exists(temp.ledger() / "missing"), "lock unexpectedly created a directory");
#ifdef _WIN32
    check(sync_directory(temp.ledger()) == DirectorySyncResult::unsupported_on_windows &&
              sync_directory(temp.root()) == DirectorySyncResult::unsupported_on_windows,
          "Win32 namespace durability caveat must be explicit");
#else
    check(sync_directory(temp.ledger()) == DirectorySyncResult::synced &&
              sync_directory(temp.root()) == DirectorySyncResult::synced,
          "POSIX directory metadata sync");
    const auto fifo = temp.ledger() / "fifo";
    check(::mkfifo(fifo.c_str(), 0600) == 0, "mkfifo fixture");
    expect_exception<std::system_error>(
        [&] { (void)DurableFile::open_existing(fifo); }, "FIFO accepted as regular file");
#endif
    std::error_code symlink_error;
    fs::create_symlink(temp.ledger() / "ledger.wal", temp.ledger() / "link.wal", symlink_error);
    if (!symlink_error) {
        expect_exception<std::system_error>(
            [&] { (void)DurableFile::open_existing(temp.ledger() / "link.wal"); },
            "symlink accepted as regular file");
        std::cout << "paths: final symlink rejected\n";
    } else {
#ifdef _WIN32
        // Creating symbolic links requires Developer Mode or privileges on
        // some Windows hosts; test creation may be unavailable.
        std::cout << "paths: symlink fixture unavailable on Windows: "
                  << symlink_error.message() << '\n';
#else
        throw std::system_error(symlink_error, "create symlink fixture");
#endif
    }
    std::cout << "paths: Unicode local path, missing/non-regular file, directory barrier OK\n";
}

// Probe exit statuses distinguish lock contention from other native errors.
constexpr int probe_acquired = 0;
constexpr int probe_busy = 3;
constexpr int probe_error = 4;
int run_lock_probe() {
    try {
        auto lock = LedgerLock::acquire(fs::current_path());
        return lock.owns_lock() ? probe_acquired : probe_error;
    } catch (const LedgerLockBusy&) {
        return probe_busy;
    } catch (const std::exception& exception) {
        std::cerr << "child lock probe error: " << exception.what() << '\n';
        return probe_error;
    }
}

int child_lock_probe(const fs::path& executable, const fs::path& ledger) {
#ifdef _WIN32
    const auto program = executable.native();
    std::wstring cmd = L"\"" + program + L"\" --lock-probe";
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(program.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                        nullptr, ledger.c_str(), &startup, &process)) {
        throw std::system_error(static_cast<int>(GetLastError()), std::system_category(),
                                "CreateProcessW lock probe");
    }
    (void)CloseHandle(process.hThread);
    const auto wait = WaitForSingleObject(process.hProcess, 5000);
    if (wait != WAIT_OBJECT_0) {
        // Only this test-created child, not any ledger/user process.
        (void)TerminateProcess(process.hProcess, static_cast<UINT>(probe_error));
        (void)WaitForSingleObject(process.hProcess, 1000);
        (void)CloseHandle(process.hProcess);
        throw std::runtime_error("lock probe failed or timed out");
    }
    DWORD code{};
    const auto got_code = GetExitCodeProcess(process.hProcess, &code);
    (void)CloseHandle(process.hProcess);
    check(got_code != FALSE, "GetExitCodeProcess lock probe");
    return static_cast<int>(code);
#else
    // exec closes the inherited parent lock descriptor (O_CLOEXEC). The new
    // child independently opens the lock file and attempts a nonblocking lock.
    const auto program = executable.native();
    const auto pid = ::fork();
    if (pid < 0) {
        throw std::system_error(errno, std::generic_category(), "fork lock probe");
    }
    if (pid == 0) {
        if (::chdir(ledger.c_str()) != 0) {
            ::_exit(probe_error);
        }
        ::execl(program.c_str(), program.c_str(), "--lock-probe", static_cast<char*>(nullptr));
        ::_exit(probe_error);
    }
    int status{};
    pid_t waited;
    do {
        waited = ::waitpid(pid, &status, 0);
    } while (waited < 0 && errno == EINTR);
    check(waited == pid && WIFEXITED(status), "lock probe child did not exit normally");
    return WEXITSTATUS(status);
#endif
}

void test_lock(const TestDirectory& temp, const fs::path& executable) {
    {
        auto first = LedgerLock::acquire(temp.ledger());
        check(first.owns_lock(), "acquire lock");
        expect_exception<LedgerLockBusy>(
            [&] { (void)LedgerLock::acquire(temp.ledger()); }, "second owner in same process admitted");
        check(child_lock_probe(executable, temp.ledger()) == probe_busy,
              "second process admitted or native lock error");
        auto moved = std::move(first);
        check(!first.owns_lock() && moved.owns_lock(), "lock move ownership");
        check(child_lock_probe(executable, temp.ledger()) == probe_busy, "move released lock early");
        auto alternate = LedgerLock::acquire(temp.other());
        alternate = std::move(moved);
        check(!moved.owns_lock() && alternate.owns_lock(), "lock move assignment");
        auto reacquired_other = LedgerLock::acquire(temp.other());
        check(reacquired_other.owns_lock(), "move assignment leaked previous lock");
        check(child_lock_probe(executable, temp.ledger()) == probe_busy, "move assignment released lock");
    }
    check(fs::exists(temp.ledger() / "ledger.lock"), "lock file must not be unlinked on close");
    check(child_lock_probe(executable, temp.ledger()) == probe_acquired,
          "second process cannot acquire after release");
    auto after = LedgerLock::acquire(temp.ledger());
    check(after.owns_lock(), "child release/reacquire");
    std::cout << "lock: same-/second-process contention, move/release and reacquire OK\n";
}

fs::path current_executable(const char* argv0) {
#ifdef _WIN32
    // Command-line narrow encoding is not reliable for Unicode executable paths.
    (void)argv0;
    std::vector<wchar_t> path(32768);
    const auto size = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
    check(size != 0 && size < path.size(), "GetModuleFileNameW");
    return fs::path(std::wstring(path.data(), size));
#else
    return fs::absolute(argv0);
#endif
}

} // namespace

int main(int argc, char** argv) {
    if (argc == 2 && std::string_view(argv[1]) == "--lock-probe") {
        return run_lock_probe();
    }
    try {
        const auto executable = current_executable(argv[0]);
        TestDirectory temp;
        test_file(temp);
        test_paths(temp);
        test_lock(temp, executable);
        std::cout << "native platform tests passed (not power-loss certification)\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "native platform test failed: " << error.what() << '\n';
        return 1;
    }
}
