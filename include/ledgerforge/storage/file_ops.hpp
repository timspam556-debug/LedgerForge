#pragma once

#include "ledgerforge/storage/durable_file.hpp"

namespace ledgerforge::storage {

// Journal-facing byte I/O seam. Implementations retain the native DurableFile
// contract: absolute checked offsets, explicit EOF only after a read proves it,
// whole-span write on success, exceptions on any I/O failure, and a real
// durability barrier for sync. A failed operation may have partially changed
// disk; the caller must fail closed rather than assume rollback.
//
// Own implementations with std::unique_ptr<FileOps>. File creation/opening,
// process ownership (LedgerLock) and directory metadata sync are separate
// lifecycle operations; this interface never acquires or replaces a lock.
class FileOps {
public:
    virtual ~FileOps() noexcept = default;
    FileOps(const FileOps&) = delete;
    FileOps& operator=(const FileOps&) = delete;

    [[nodiscard]] virtual ReadResult read_exact(std::uint64_t offset,
                                                std::span<std::byte> bytes) = 0;
    virtual void write_all(std::uint64_t offset, std::span<const std::byte> bytes) = 0;
    [[nodiscard]] virtual std::uint64_t size() const = 0;
    virtual void truncate(std::uint64_t new_size) = 0;
    virtual void sync() = 0;
    virtual void close() = 0;

protected:
    FileOps() noexcept = default;
    FileOps(FileOps&&) noexcept = default;
    FileOps& operator=(FileOps&&) noexcept = default;
};

// Production adapter owns the moved native handle and forwards every operation
// without interpreting native I/O errors or wrapping them as EOF or success.
// Destruction releases the handle even if the caller did not explicitly close;
// only explicit close reports close errors, as with DurableFile.
class NativeFileOps final : public FileOps {
public:
    explicit NativeFileOps(DurableFile&& file) noexcept;
    ~NativeFileOps() noexcept override = default;
    NativeFileOps(NativeFileOps&&) noexcept = default;
    NativeFileOps& operator=(NativeFileOps&&) noexcept = default;
    NativeFileOps(const NativeFileOps&) = delete;
    NativeFileOps& operator=(const NativeFileOps&) = delete;

    [[nodiscard]] ReadResult read_exact(std::uint64_t offset,
                                        std::span<std::byte> bytes) override;
    void write_all(std::uint64_t offset, std::span<const std::byte> bytes) override;
    [[nodiscard]] std::uint64_t size() const override;
    void truncate(std::uint64_t new_size) override;
    void sync() override;
    void close() override;

private:
    DurableFile file_;
};

} // namespace ledgerforge::storage
