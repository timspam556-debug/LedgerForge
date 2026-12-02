#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <span>

namespace ledgerforge::storage {

// eof is true only after a native read proves end-of-file before filling
// the requested span. An empty span succeeds with {0, false}.
// On I/O failure an exception is thrown; no successful/EOF result is returned.
struct ReadResult {
    std::size_t bytes_read;
    bool eof;
};

// Native, unbuffered-by-this-library, read/write file. This is a byte-level
// adapter; the caller owns the ledger lock and bounds before using it.
// Single owner: do not call concurrent operations on one DurableFile.
// Offsets are absolute byte positions, limited to INT64_MAX. Reading at or
// past EOF is allowed; writes may extend the file (the WAL must use append).
// A partial failed write or failed flush is ambiguous: stop serving, do not
// retry a logical transaction as though no bytes were written.
class DurableFile {
public:
    [[nodiscard]] static DurableFile create_new(const std::filesystem::path& path);
    [[nodiscard]] static DurableFile open_existing(const std::filesystem::path& path);

    ~DurableFile() noexcept;
    DurableFile(DurableFile&& other) noexcept;
    DurableFile& operator=(DurableFile&& other) noexcept;
    DurableFile(const DurableFile&) = delete;
    DurableFile& operator=(const DurableFile&) = delete;

    [[nodiscard]] bool is_open() const noexcept;
    [[nodiscard]] ReadResult read_exact(std::uint64_t offset, std::span<std::byte> bytes);
    void write_all(std::uint64_t offset, std::span<const std::byte> bytes);
    [[nodiscard]] std::uint64_t size() const;
    void truncate(std::uint64_t new_size);
    // Native fsync / FlushFileBuffers, not a C++ stream flush. Throws on failure.
    void sync();
    // Idempotent. Explicit close reports native errors; destructor is best effort.
    void close();

private:
#ifdef _WIN32
    using Handle = void*;
    static constexpr Handle invalid_handle = nullptr;
#else
    using Handle = int;
    static constexpr Handle invalid_handle = -1;
#endif
    explicit DurableFile(Handle handle) noexcept : handle_(handle) {}
    void require_open() const;
    void close_noexcept() noexcept;

    Handle handle_ = invalid_handle;
};

enum class DirectorySyncResult {
    synced,
    unsupported_on_windows
};

// Sync an EXISTING local directory with fsync on Linux. For newly created
// ledger directories the caller must separately sync the directory and its
// parent, not assume a WAL flush persists namespace creation.
// Windows deliberately returns unsupported_on_windows instead of advertising
// a directory metadata power-loss guarantee; the caller must expose that caveat.
[[nodiscard]] DirectorySyncResult sync_directory(const std::filesystem::path& path);

} // namespace ledgerforge::storage
