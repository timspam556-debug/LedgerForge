#include "durable_runner.hpp"
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <streambuf>
#include <string>
#include <utility>

namespace fs = std::filesystem;
using namespace ledgerforge;
using durable_cli::run_durable;
namespace {
#define CHECK(...) do { \
    if (!(__VA_ARGS__)) { \
        std::cerr << __FILE__ << ':' << __LINE__ << ": " #__VA_ARGS__ << '\n'; \
        std::exit(1); \
    } \
} while (false)

const std::string status = "{\"v\":1,\"op\":\"get_status\"}\n";
const std::string create = "{\"v\":1,\"op\":\"create_account\",\"request_id\":\"00000000000000000000000000000001\",\"account_id\":\"42\"}\n";
const std::string later = "{\"v\":1,\"op\":\"create_account\",\"request_id\":\"00000000000000000000000000000002\",\"account_id\":\"43\"}\n";
const std::string status_response = "{\"v\":1,\"status\":\"OK\",\"supply\":\"100\",\"observed_seq\":\"0\",\"account_count\":\"1\"}\n";
const std::string create_response = "{\"v\":1,\"status\":\"APPLIED\",\"request_id\":\"00000000000000000000000000000001\",\"commit_seq\":\"1\",\"replayed\":false}\n";
const std::string replay_response = "{\"v\":1,\"status\":\"APPLIED\",\"request_id\":\"00000000000000000000000000000001\",\"commit_seq\":\"1\",\"replayed\":true}\n";

class TempRoot {
public:
    TempRoot() {
        const auto token = std::chrono::steady_clock::now().time_since_epoch().count();
        for (int attempt = 0; attempt < 100; ++attempt) {
            path = fs::temp_directory_path() / ("ledgerforge-durable-cli-" + std::to_string(token) + "-" + std::to_string(attempt));
            if (fs::create_directory(path)) return;
        }
        throw std::runtime_error("temp root creation failed");
    }
    ~TempRoot() { std::error_code ec; fs::remove_all(path, ec); }
    fs::path path;
};

class FaultReadBuffer : public std::streambuf {
public:
    explicit FaultReadBuffer(std::string bytes) : bytes_(std::move(bytes)) {}
protected:
    int_type underflow() override {
        if (position_ == bytes_.size()) throw std::ios_base::failure("injected read");
        byte_ = bytes_[position_++];
        setg(&byte_, &byte_, &byte_ + 1);
        return traits_type::to_int_type(byte_);
    }
private:
    std::string bytes_;
    std::size_t position_ = 0;
    char byte_ = 0;
};

class ShortWrite : public std::stringbuf {
protected:
    std::streamsize xsputn(const char* bytes, std::streamsize count) override {
        return std::stringbuf::xsputn(bytes, count / 2);
    }
};
class FlushFailure : public std::stringbuf {
protected:
    int sync() override { return -1; }
};

void assert_reopen(const fs::path& dir, bool committed) {
    auto reopen = engine::SerialLedger::open_existing(dir);
    CHECK(reopen.ledger->get_status().sequence == (committed ? 1U : 0U));
    CHECK(!reopen.ledger->get_account(43).balance);
    CHECK(reopen.ledger->get_account(42).balance.has_value() == committed);
    const auto size = fs::file_size(dir / "ledger.wal");
    CHECK(size == (committed ? 100U : 40U));
    if (committed) {
        std::istringstream input(create);
        std::ostringstream output, errors;
        CHECK(run_durable(input, output, errors, *reopen.ledger) == 0);
        CHECK(output.str() == replay_response);
        CHECK(fs::file_size(dir / "ledger.wal") == size);
    }
    reopen.ledger->close();
}

template<class Buffer>
void failed_delivery(const fs::path& dir, bool flush) {
    auto init = engine::SerialLedger::initialize(dir, 100);
    std::istringstream input(create + later);
    Buffer buffer;
    std::ostream output(&buffer);
    if (flush) output.exceptions(std::ios::failbit | std::ios::badbit);
    std::ostringstream errors;
    CHECK(run_durable(input, output, errors, *init.ledger) != 0);
    CHECK(errors.str().find("outcome may have committed") != std::string::npos);
    CHECK(input.tellg() == std::streampos(static_cast<std::streamoff>(create.size())));
    CHECK(buffer.str() == (flush ? create_response : create_response.substr(0, create_response.size() / 2)));
    init.ledger->close();
    assert_reopen(dir, true);
}

void failed_input(const fs::path& dir) {
    auto init = engine::SerialLedger::initialize(dir, 100);
    FaultReadBuffer buffer(status + create.substr(0, create.size()-1));
    std::istream input(&buffer);
    std::ostringstream output, errors;
    CHECK(run_durable(input, output, errors, *init.ledger) != 0);
    CHECK(input.bad());
    CHECK(output.str() == status_response);
    CHECK(errors.str().find("not executed") != std::string::npos);
    init.ledger->close();
    assert_reopen(dir, false);
}

void unavailable_output(const fs::path& dir) {
    auto init = engine::SerialLedger::initialize(dir, 100);
    std::istringstream input(create);
    std::ostringstream output, errors;
    output.setstate(std::ios::badbit);
    CHECK(run_durable(input, output, errors, *init.ledger) != 0);
    CHECK(input.tellg() == std::streampos(0));
    CHECK(output.str().empty());
    init.ledger->close();
    CHECK(run_durable(input, output, errors, *init.ledger) != 0);
    assert_reopen(dir, false);
}
} // namespace

int main() {
    TempRoot root;
    failed_delivery<ShortWrite>(root.path / "short", false);
    failed_delivery<FlushFailure>(root.path / "flush", true);
    failed_input(root.path / "input");
    unavailable_output(root.path / "unavailable");
    std::cout << "durable stream failure tests pass\n";
}
