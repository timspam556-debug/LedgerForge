#include "ledgerforge/storage/file_ops.hpp"

#include <utility>

namespace ledgerforge::storage {

NativeFileOps::NativeFileOps(DurableFile&& file) noexcept
    : file_(std::move(file)) {}

ReadResult NativeFileOps::read_exact(std::uint64_t offset, std::span<std::byte> bytes) {
    return file_.read_exact(offset, bytes);
}

void NativeFileOps::write_all(std::uint64_t offset, std::span<const std::byte> bytes) {
    file_.write_all(offset, bytes);
}

std::uint64_t NativeFileOps::size() const {
    return file_.size();
}

void NativeFileOps::truncate(std::uint64_t new_size) {
    file_.truncate(new_size);
}

void NativeFileOps::sync() {
    file_.sync();
}

void NativeFileOps::close() {
    file_.close();
}

} // namespace ledgerforge::storage
