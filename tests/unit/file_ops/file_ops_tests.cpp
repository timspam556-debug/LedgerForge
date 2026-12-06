#include "ledgerforge/storage/file_ops.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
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

#ifdef __linux__
#include <cerrno>
#include <signal.h>
#include <sys/resource.h>
#endif

using ledgerforge::storage::DurableFile;
using ledgerforge::storage::FileOps;
using ledgerforge::storage::NativeFileOps;
using ledgerforge::storage::ReadResult;
namespace fs = std::filesystem;

namespace {

static_assert(std::has_virtual_destructor_v<FileOps>);
static_assert(std::is_abstract_v<FileOps>);
static_assert(std::is_nothrow_destructible_v<NativeFileOps>);
static_assert(!std::is_copy_constructible_v<NativeFileOps>);
static_assert(!std::is_copy_assignable_v<NativeFileOps>);
static_assert(std::is_nothrow_move_constructible_v<NativeFileOps>);
static_assert(std::is_nothrow_move_assignable_v<NativeFileOps>);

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

class TestFiles {
public:
    TestFiles() {
        const auto suffix = std::chrono::steady_clock::now().time_since_epoch().count();
        for (int attempt = 0; attempt < 100; ++attempt) {
            auto path = fs::temp_directory_path() /
                        ("ledgerforge-file-ops-" + std::to_string(suffix) + "-" +
                         std::to_string(attempt));
            if (fs::create_directory(path)) {
                root_ = std::move(path);
                return;
            }
        }
        throw std::runtime_error("could not create isolated file-ops test directory");
    }
    ~TestFiles() noexcept {
        std::error_code ec;
        for (const auto* name : {"data.wal", "old.wal", "error.wal"}) {
            fs::remove(root_ / name, ec);
        }
        fs::remove(root_, ec);
    }
    TestFiles(const TestFiles&) = delete;
    TestFiles& operator=(const TestFiles&) = delete;

    [[nodiscard]] fs::path path(const char* name) const { return root_ / name; }

private:
    fs::path root_;
};

// On Linux, reopening a file alone does not demonstrate that the previous
// descriptor was closed (the filesystem permits multiple handles). Count
// only entries in our own process's descriptor directory, without reading
// any descriptor targets. If procfs is unavailable, the reopen still runs.
std::optional<std::size_t> own_open_descriptor_count() {
#ifdef __linux__
    std::error_code ec;
    fs::directory_iterator entry("/proc/self/fd", ec), end;
    if (ec) {
        return std::nullopt;
    }
    std::size_t count = 0;
    while (entry != end) {
        ++count;
        entry.increment(ec);
        if (ec) {
            return std::nullopt;
        }
    }
    return count;
#else
    return std::nullopt;
#endif
}

void test_native_interface(const TestFiles& files) {
    const auto path = files.path("data.wal");
    const auto descriptors_before = own_open_descriptor_count();
    {
        auto durable = DurableFile::create_new(path);
        std::unique_ptr<FileOps> ops = std::make_unique<NativeFileOps>(std::move(durable));
        check(!durable.is_open(), "adapter must take exclusive native ownership");
        const auto& readonly = *ops;
        check(readonly.size() == 0, "new file size through const interface");

        std::array<std::byte, 5> buffer{};
        auto result = ops->read_exact(0, buffer);
        check(result.bytes_read == 0 && result.eof, "empty file EOF");
        constexpr std::array bytes{std::byte{1}, std::byte{2}, std::byte{3}};
        ops->write_all(0, bytes);
        ops->sync();
        check(readonly.size() == bytes.size(), "write and size through interface");

        buffer.fill(std::byte{0xff});
        result = ops->read_exact(0, buffer);
        check(result.bytes_read == bytes.size() && result.eof, "partial read must preserve native EOF");
        check(std::equal(bytes.begin(), bytes.end(), buffer.begin()) &&
                  buffer[3] == std::byte{0xff} && buffer[4] == std::byte{0xff},
              "partial read prefix/suffix");
        result = ops->read_exact(0, std::span{buffer}.first(bytes.size()));
        check(result.bytes_read == bytes.size() && !result.eof, "exact read is not EOF");
        result = ops->read_exact(3, buffer);
        check(result.bytes_read == 0 && result.eof, "boundary read is EOF");

        constexpr std::array replacement{std::byte{9}};
        ops->write_all(1, replacement);
        ops->truncate(2);
        ops->sync();
        check(readonly.size() == 2, "truncate/size");
        result = ops->read_exact(0, std::span{buffer}.first(2));
        check(result.bytes_read == 2 && !result.eof && buffer[0] == std::byte{1} &&
                  buffer[1] == replacement[0], "absolute write/truncate byte semantics");

        constexpr std::uint64_t max_offset =
            static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
        expect_exception<std::out_of_range>(
            [&] { (void)ops->read_exact(max_offset, buffer); }, "range read must propagate error");
        expect_exception<std::out_of_range>(
            [&] { ops->write_all(max_offset, bytes); }, "range write must propagate error");
        expect_exception<std::out_of_range>(
            [&] { ops->truncate(max_offset + 1U); }, "range truncate must propagate error");
        check(readonly.size() == 2, "invalid mutation changed size");
        // No explicit close here: exercise virtual destruction/RAII.
    }
    const auto descriptors_after = own_open_descriptor_count();
    if (descriptors_before && descriptors_after) {
        check(*descriptors_before == *descriptors_after, "virtual destructor leaked native descriptor");
    }
    {
        std::unique_ptr<FileOps> reopened =
            std::make_unique<NativeFileOps>(DurableFile::open_existing(path));
        std::array<std::byte, 3> buffer{};
        const auto result = reopened->read_exact(0, buffer);
        check(result.bytes_read == 2 && result.eof && buffer[0] == std::byte{1} &&
                  buffer[1] == std::byte{9},
              "destructor release/reopen must preserve bytes");

        reopened->close();
        reopened->close(); // same idempotent native close
        expect_exception<std::logic_error>(
            [&] { (void)reopened->read_exact(0, buffer); }, "closed read masqueraded as EOF");
        expect_exception<std::logic_error>(
            [&] { reopened->write_all(0, buffer); }, "closed write reported success");
        expect_exception<std::logic_error>(
            [&] { (void)reopened->size(); }, "closed size reported success");
        expect_exception<std::logic_error>(
            [&] { reopened->truncate(0); }, "closed truncate reported success");
        expect_exception<std::logic_error>(
            [&] { reopened->sync(); }, "closed sync reported success");
    }
    std::cout << "native interface: bytes/EOF, bounds/error, truncate/sync, close/destructor/reopen OK\n";
}

void test_move(const TestFiles& files) {
    auto backing = DurableFile::open_existing(files.path("data.wal"));
    NativeFileOps first(std::move(backing));
    check(!backing.is_open(), "native file must be moved");
    NativeFileOps moved(std::move(first));
    expect_exception<std::logic_error>([&] { (void)first.size(); }, "moved-from adapter still owns file");
    check(moved.size() == 2, "move construction lost file");
    NativeFileOps destination(DurableFile::create_new(files.path("old.wal")));
    const auto descriptors_before = own_open_descriptor_count();
    destination = std::move(moved);
    const auto descriptors_after = own_open_descriptor_count();
    if (descriptors_before && descriptors_after) {
        check(*descriptors_before == *descriptors_after + 1,
              "move assignment must release exactly the previous handle");
    }
    check(destination.size() == 2, "move assignment lost file");
    expect_exception<std::logic_error>([&] { (void)moved.size(); }, "move assignment duplicated handle");
    auto previous = DurableFile::open_existing(files.path("old.wal"));
    check(previous.size() == 0, "move assignment leaked or modified prior file");
    destination.close();
    std::cout << "move-only adapter: construction/assignment release exactly one prior owner OK\n";
}

// Model a read I/O failure through the abstract seam without corrupting a real
// ledger or relying on a particular filesystem failure. This is a minimal test
// double only, not the later scripted WAL fault adapter.
class ReadFailure final : public FileOps {
public:
    [[nodiscard]] ReadResult read_exact(std::uint64_t, std::span<std::byte>) override {
        throw std::system_error(std::make_error_code(std::errc::io_error), "injected read");
    }
    void write_all(std::uint64_t, std::span<const std::byte>) override {
        throw std::logic_error("unexpected write");
    }
    [[nodiscard]] std::uint64_t size() const override { return 0; }
    void truncate(std::uint64_t) override { throw std::logic_error("unexpected truncate"); }
    void sync() override { throw std::logic_error("unexpected sync"); }
    void close() override {}
};

void test_read_error() {
    std::unique_ptr<FileOps> ops = std::make_unique<ReadFailure>();
    std::array<std::byte, 1> buffer{};
    try {
        (void)ops->read_exact(0, buffer);
    } catch (const std::system_error& error) {
        check(error.code() == std::make_error_code(std::errc::io_error),
              "read failure code changed through interface");
        std::cout << "abstract read I/O failure remains exception, not EOF\n";
        return;
    }
    throw std::runtime_error("abstract read I/O error swallowed");
}

#ifdef __linux__
// Force an actual native pwrite error using only this test process: a zero
// soft file-size limit and ignored SIGXFSZ produce EFBIG on an empty regular
// file. Restore both settings even on exceptions. We never write a large
// file, alter system policy, or mutate another process.
class FileSizeLimit {
public:
    FileSizeLimit() {
        if (::getrlimit(RLIMIT_FSIZE, &original_limit_) != 0) {
            throw std::system_error(errno, std::generic_category(), "getrlimit");
        }
        struct sigaction action{};
        action.sa_handler = SIG_IGN;
        if (::sigemptyset(&action.sa_mask) != 0 ||
            ::sigaction(SIGXFSZ, &action, &original_action_) != 0) {
            throw std::system_error(errno, std::generic_category(), "sigaction");
        }
        auto limited = original_limit_;
        limited.rlim_cur = 0;
        if (::setrlimit(RLIMIT_FSIZE, &limited) != 0) {
            const auto code = errno;
            (void)::sigaction(SIGXFSZ, &original_action_, nullptr);
            throw std::system_error(code, std::generic_category(), "setrlimit");
        }
    }

    ~FileSizeLimit() noexcept {
        const auto limit_result = ::setrlimit(RLIMIT_FSIZE, &original_limit_);
        const auto signal_result = ::sigaction(SIGXFSZ, &original_action_, nullptr);
        if (limit_result != 0 || signal_result != 0) {
            std::terminate();
        }
    }
    FileSizeLimit(const FileSizeLimit&) = delete;
    FileSizeLimit& operator=(const FileSizeLimit&) = delete;

private:
    struct rlimit original_limit_{};
    struct sigaction original_action_{};
};

void test_native_io_error(const TestFiles& files) {
    std::unique_ptr<FileOps> ops =
        std::make_unique<NativeFileOps>(DurableFile::create_new(files.path("error.wal")));
    constexpr std::array byte{std::byte{42}};
    bool saw_native_error = false;
    {
        FileSizeLimit limit;
        try {
            ops->write_all(0, byte);
        } catch (const std::system_error& error) {
            saw_native_error = error.code() == std::error_code(EFBIG, std::generic_category());
        }
    }
    check(saw_native_error, "actual pwrite EFBIG must be forwarded, not successful");
    check(ops->size() == 0, "failed zero-limit write extended file");
    ops->write_all(0, byte);
    ops->sync();
    std::array<std::byte, 1> output{};
    const auto result = ops->read_exact(0, output);
    check(result.bytes_read == 1 && !result.eof && output == byte,
          "restored test limit should permit native operation");
    std::cout << "Linux native write error: pwrite EFBIG propagated unchanged\n";
}
#endif

} // namespace

int main() {
    try {
        TestFiles files;
        test_native_interface(files);
        test_move(files);
        test_read_error();
#ifdef __linux__
        test_native_io_error(files);
#else
        std::cout << "Linux-only EFBIG test not run on this OS\n";
#endif
        std::cout << "file-ops seam tests passed (not WAL recovery/durability certification)\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "file-ops seam tests failed: " << error.what() << '\n';
        return 1;
    }
}
