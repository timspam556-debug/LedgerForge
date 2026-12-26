#include "ledgerforge/storage/durable_file.hpp"

#include "native_io.hpp"

#include <algorithm>
#include <limits>
#include <stdexcept>
#include <utility>

namespace ledgerforge::storage {
namespace {

constexpr auto max_offset = static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
// Keep individual transfers safely within ssize_t / DWORD limits, independently
// of caller span size.
constexpr std::size_t io_chunk_size = 1024U * 1024U;

void check_range(std::uint64_t offset, std::size_t length = 0) {
    if (offset > max_offset || length > max_offset - offset) {
        throw std::out_of_range("file offset or byte range exceeds INT64_MAX");
    }
}

detail::NativeHandle open_file(const std::filesystem::path& path, bool create_new) {
#ifdef _WIN32
    auto handle = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ,
                              nullptr, create_new ? CREATE_NEW : OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        detail::throw_win_error(create_new ? "CreateFileW(CREATE_NEW)" :
                                             "CreateFileW(OPEN_EXISTING)");
    }
#else
    const auto flags = O_RDWR | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK |
                       (create_new ? O_CREAT | O_EXCL : 0);
    int handle;
    do {
        handle = ::open(path.c_str(), flags, 0600);
    } while (handle < 0 && errno == EINTR);
    if (handle < 0) {
        detail::throw_posix_error(create_new ? "open(O_CREAT|O_EXCL)" : "open existing file");
    }
#endif
    detail::HandleGuard guard(handle);
    detail::require_regular_file(guard.get());
    return guard.release();
}

#ifdef _WIN32
void seek_file(HANDLE handle, std::uint64_t offset) {
    LARGE_INTEGER position{};
    position.QuadPart = static_cast<LONGLONG>(offset); // validated by caller
    if (!SetFilePointerEx(handle, position, nullptr, FILE_BEGIN)) {
        detail::throw_win_error("SetFilePointerEx");
    }
}
#else
static_assert(std::numeric_limits<off_t>::digits >= 63,
              "DurableFile requires a 64-bit file-offset type");
#endif

} // namespace

DurableFile DurableFile::create_new(const std::filesystem::path& path) {
    return DurableFile(open_file(path, true));
}
DurableFile DurableFile::open_existing(const std::filesystem::path& path) {
    return DurableFile(open_file(path, false));
}

DurableFile::~DurableFile() noexcept { close_noexcept(); }

DurableFile::DurableFile(DurableFile&& other) noexcept
    : handle_(std::exchange(other.handle_, invalid_handle)) {}
DurableFile& DurableFile::operator=(DurableFile&& other) noexcept {
    if (this != &other) {
        close_noexcept();
        handle_ = std::exchange(other.handle_, invalid_handle);
    }
    return *this;
}

bool DurableFile::is_open() const noexcept { return handle_ != invalid_handle; }

void DurableFile::require_open() const {
    if (!is_open()) {
        throw std::logic_error("DurableFile is closed");
    }
}
void DurableFile::close_noexcept() noexcept {
    detail::close_noexcept(std::exchange(handle_, invalid_handle));
}
void DurableFile::close() {
    detail::close_checked(std::exchange(handle_, invalid_handle));
}

ReadResult DurableFile::read_exact(std::uint64_t offset, std::span<std::byte> bytes) {
    require_open();
    check_range(offset, bytes.size());
    std::size_t total = 0;
#ifdef _WIN32
    if (!bytes.empty()) {
        seek_file(handle_, offset);
    }
#endif
    while (total < bytes.size()) {
        const auto count = std::min(io_chunk_size, bytes.size() - total);
#ifdef _WIN32
        DWORD n = 0;
        if (!ReadFile(handle_, bytes.data() + total, static_cast<DWORD>(count), &n, nullptr)) {
            const auto error = GetLastError();
            if (error == ERROR_HANDLE_EOF) {
                return {total, true};
            }
            detail::throw_win_error("ReadFile", error);
        }
#else
        auto n = ::pread(handle_, bytes.data() + total, count,
                         static_cast<off_t>(offset + total));
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            detail::throw_posix_error("pread");
        }
#endif
        const auto transferred = static_cast<std::size_t>(n);
        if (transferred == 0) {
            return {total, true}; // native EOF, not a failed/short read
        }
        if (transferred > count) {
            throw std::system_error(std::make_error_code(std::errc::io_error),
                                    "native read returned impossible byte count");
        }
        total += transferred;
    }
    return {total, false};
}

void DurableFile::write_all(std::uint64_t offset, std::span<const std::byte> bytes) {
    require_open();
    check_range(offset, bytes.size());
    std::size_t total = 0;
#ifdef _WIN32
    if (!bytes.empty()) {
        seek_file(handle_, offset);
    }
#endif
    while (total < bytes.size()) {
        const auto count = std::min(io_chunk_size, bytes.size() - total);
#ifdef _WIN32
        DWORD n = 0;
        if (!WriteFile(handle_, bytes.data() + total, static_cast<DWORD>(count), &n, nullptr)) {
            detail::throw_win_error("WriteFile");
        }
#else
        auto n = ::pwrite(handle_, bytes.data() + total, count,
                          static_cast<off_t>(offset + total));
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            detail::throw_posix_error("pwrite");
        }
#endif
        const auto transferred = static_cast<std::size_t>(n);
        if (transferred == 0 || transferred > count) {
            // Do not spin forever, manufacture success, or retry a logical
            // transaction on the assumption that earlier bytes were not written.
            throw std::system_error(std::make_error_code(std::errc::io_error),
                                    "native write made no progress or returned impossible count");
        }
        total += transferred;
    }
}

std::uint64_t DurableFile::size() const {
    require_open();
#ifdef _WIN32
    LARGE_INTEGER result{};
    if (!GetFileSizeEx(handle_, &result)) {
        detail::throw_win_error("GetFileSizeEx");
    }
    const auto signed_size = result.QuadPart;
#else
    const auto signed_size = detail::stat_handle(handle_).st_size;
#endif
    if (signed_size < 0) {
        throw std::system_error(std::make_error_code(std::errc::io_error),
                                "native file size is negative");
    }
    const auto result_size = static_cast<std::uint64_t>(signed_size);
    check_range(result_size);
    return result_size;
}

void DurableFile::truncate(std::uint64_t new_size) {
    require_open();
    check_range(new_size);
#ifdef _WIN32
    seek_file(handle_, new_size);
    if (!SetEndOfFile(handle_)) {
        detail::throw_win_error("SetEndOfFile");
    }
#else
    int rc;
    do {
        rc = ::ftruncate(handle_, static_cast<off_t>(new_size));
    } while (rc < 0 && errno == EINTR);
    if (rc != 0) {
        detail::throw_posix_error("ftruncate");
    }
#endif
}

void DurableFile::sync() {
    require_open();
#ifdef _WIN32
    if (!FlushFileBuffers(handle_)) {
        detail::throw_win_error("FlushFileBuffers");
    }
#else
    detail::sync_handle(handle_);
#endif
}

DirectorySyncResult sync_directory(const std::filesystem::path& path) {
#ifdef _WIN32
    const auto attributes = GetFileAttributesW(path.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES) {
        detail::throw_win_error("GetFileAttributesW(directory)");
    }
    if ((attributes & FILE_ATTRIBUTE_DIRECTORY) == 0 ||
        (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
        throw std::system_error(std::make_error_code(std::errc::not_a_directory),
                                "expected a non-reparse directory");
    }
    return DirectorySyncResult::unsupported_on_windows;
#else
    int handle;
    do {
        handle = ::open(path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    } while (handle < 0 && errno == EINTR);
    if (handle < 0) {
        detail::throw_posix_error("open directory");
    }
    detail::HandleGuard guard(handle);
    detail::sync_handle(handle);
    detail::close_checked(guard.release());
    return DirectorySyncResult::synced;
#endif
}

} // namespace ledgerforge::storage
