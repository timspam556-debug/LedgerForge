#include "request_file.hpp"
#include <ledgerforge/transport/command_codec.hpp>

#include <array>
#include <cerrno>
#include <span>
#include <stdexcept>
#include <string_view>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <bcrypt.h>
#else
#include <sys/random.h>
#endif

namespace ledgerforge::client {
namespace {
constexpr std::size_t max_file_bytes = transport::command_max_bytes + 1;

void fill_random(domain::RequestId& id) {
#ifdef _WIN32
    if (BCryptGenRandom(nullptr, reinterpret_cast<PUCHAR>(id.data()),
                        static_cast<ULONG>(id.size()), BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0)
        throw std::runtime_error("OS entropy unavailable; supply an explicit request ID");
#else
    std::size_t filled = 0;
    for (unsigned attempt = 0; filled < id.size() && attempt < 32; ++attempt) {
        const auto n = ::getrandom(id.data() + filled, id.size() - filled, GRND_NONBLOCK);
        if (n > 0) filled += static_cast<std::size_t>(n);
        else if (n < 0 && errno == EINTR) continue;
        else throw std::runtime_error("OS entropy unavailable; supply an explicit request ID");
    }
    if (filled != id.size())
        throw std::runtime_error("OS entropy unavailable; supply an explicit request ID");
#endif
}

std::filesystem::path parent_of(const std::filesystem::path& path) {
    auto parent = path.parent_path();
    if (parent.empty()) parent = std::filesystem::path(".");
    return parent;
}

std::string read_exact_line(storage::DurableFile& file) {
    const auto size = file.size();
    if (size == 0 || size > max_file_bytes)
        throw std::invalid_argument("invalid retained request size");
    std::array<std::byte, max_file_bytes> raw{};
    const auto count = static_cast<std::size_t>(size);
    const auto read = file.read_exact(0, std::span(raw).first(count));
    std::array<std::byte, 1> extra{};
    const auto eof = file.read_exact(size, extra);
    if (read.bytes_read != count || read.eof || eof.bytes_read != 0 || !eof.eof ||
        file.size() != size)
        throw std::invalid_argument("incomplete or changing retained request file");
    return std::string(reinterpret_cast<const char*>(raw.data()), count);
}

domain::Mutation validate_line(const std::string& line) {
    if (line.empty() || line.back() != '\n')
        throw std::invalid_argument("retained request lacks final LF");
    const auto result = transport::decode_command(std::string_view(line).substr(0, line.size() - 1));
    if (result.status != domain::Status::ok || !result.command)
        throw std::invalid_argument("invalid retained mutation");
    const auto* mutation = std::get_if<domain::Mutation>(&*result.command);
    if (!mutation || canonical_line(*mutation) != line)
        throw std::invalid_argument("retained request is not a single canonical mutation line");
    return *mutation;
}
} // namespace

domain::RequestId generate_request_id() {
    for (unsigned attempt = 0; attempt < 4; ++attempt) {
        domain::RequestId id{};
        fill_random(id);
        if (domain::valid_request_id(id)) return id;
    }
    throw std::runtime_error("OS entropy did not produce a nonzero ID; supply an explicit ID");
}

std::string canonical_line(const domain::Mutation& mutation) {
    if (!domain::valid_mutation(mutation)) throw std::invalid_argument("invalid mutation");
    const auto id = domain::format_request_id(mutation.request_id);
    if (const auto* create = std::get_if<domain::CreateAccount>(&mutation.payload)) {
        return "{\"v\":1,\"op\":\"create_account\",\"request_id\":\"" + id +
               "\",\"account_id\":\"" + std::to_string(create->account_id) + "\"}\n";
    }
    const auto& transfer = std::get<domain::Transfer>(mutation.payload);
    return "{\"v\":1,\"op\":\"transfer\",\"request_id\":\"" + id +
           "\",\"from\":\"" + std::to_string(transfer.from) + "\",\"to\":\"" +
           std::to_string(transfer.to) + "\",\"amount\":\"" +
           std::to_string(transfer.amount) + "\"}\n";
}

std::string outcome_line(const domain::RequestId& id) {
    if (!domain::valid_request_id(id)) throw std::invalid_argument("invalid request ID");
    return "{\"v\":1,\"op\":\"get_outcome\",\"request_id\":\"" +
           domain::format_request_id(id) + "\"}\n";
}

storage::DirectorySyncResult save_request(const std::filesystem::path& path,
                                          const domain::Mutation& mutation) {
    const auto line = canonical_line(mutation);
    // Verify that the exact generated frame is accepted by the common codec.
    if (validate_line(line) != mutation)
        throw std::logic_error("canonical request codec mismatch");
    auto file = storage::DurableFile::create_new(path);
    file.write_all(0, std::as_bytes(std::span(line.data(), line.size())));
    file.sync();
    file.close();
    return storage::sync_directory(parent_of(path));
}

RetainedRequest load_request(const std::filesystem::path& path,
                             storage::DirectorySyncResult& directory_sync) {
    auto file = storage::DurableFile::open_existing(path);
    auto line = read_exact_line(file);
    const auto mutation = validate_line(line);
    // A user could have copied a canonical file or observed a failed save.
    // Reaffirm file and namespace barriers before emitting/sending the ID.
    file.sync();
    if (read_exact_line(file) != line)
        throw std::invalid_argument("retained request changed during verification");
    file.close();
    directory_sync = storage::sync_directory(parent_of(path));
    return {mutation, std::move(line)};
}
} // namespace ledgerforge::client
