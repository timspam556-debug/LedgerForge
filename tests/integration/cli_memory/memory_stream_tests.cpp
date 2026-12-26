#include "memory_runner.hpp"

#include <cstdlib>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <streambuf>
#include <string>
#include <utility>

using ledgerforge::memory_cli::run_memory;

namespace {
#define CHECK(...) do { \
    if (!(__VA_ARGS__)) { \
        std::cerr << __FILE__ << ':' << __LINE__ << ": " #__VA_ARGS__ << '\n'; \
        std::exit(1); \
    } \
} while (false)

const std::string get_status = "{\"v\":1,\"op\":\"get_status\"}\n";
const std::string create = "{\"v\":1,\"op\":\"create_account\",\"request_id\":\"0123456789abcdef0011223344556677\",\"account_id\":\"42\"}\n";
const std::string status_response =
    "{\"mode\":\"memory\",\"durable\":false,\"result\":{\"v\":1,\"status\":\"OK\",\"supply\":\"100\",\"observed_seq\":\"0\",\"account_count\":\"1\"}}\n";
const std::string create_response =
    "{\"mode\":\"memory\",\"durable\":false,\"result\":{\"v\":1,\"status\":\"APPLIED\",\"request_id\":\"0123456789abcdef0011223344556677\",\"commit_seq\":\"1\",\"replayed\":false}}\n";

class FaultReadBuffer : public std::streambuf {
public:
    explicit FaultReadBuffer(std::string bytes) : bytes_(std::move(bytes)) {}

protected:
    int_type underflow() override {
        if (position_ == bytes_.size()) {
            throw std::ios_base::failure("injected input failure");
        }
        byte_ = bytes_[position_++];
        setg(&byte_, &byte_, &byte_ + 1);
        return traits_type::to_int_type(byte_);
    }

private:
    std::string bytes_;
    std::size_t position_ = 0;
    char byte_ = 0;
};

class ShortWriteBuffer : public std::stringbuf {
protected:
    std::streamsize xsputn(const char* bytes, std::streamsize size) override {
        const auto count = size > 1 ? size / 2 : 0;
        return std::stringbuf::xsputn(bytes, count);
    }
};

class FlushFailBuffer : public std::stringbuf {
protected:
    int sync() override { return -1; }
};

void input_failure_stops_partial_command() {
    // First complete status is answered; partial create followed by I/O
    // failure never produces another response or enters the mutation path.
    FaultReadBuffer buffer(get_status + create.substr(0, create.size() - 1));
    std::istream input(&buffer);
    std::ostringstream output;
    std::ostringstream errors;
    CHECK(run_memory(input, output, errors, 100) != 0);
    CHECK(output.str() == status_response);
    CHECK(!errors.str().empty());
    CHECK(input.bad());
}

void output_failure_stops_before_next_command() {
    std::istringstream input(create + get_status);
    ShortWriteBuffer buffer;
    std::ostream output(&buffer);
    std::ostringstream errors;
    CHECK(run_memory(input, output, errors, 100) != 0);
    CHECK(buffer.str() == create_response.substr(0, create_response.size() / 2));
    CHECK(!errors.str().empty());
    CHECK(input.tellg() == std::streampos(static_cast<std::streamoff>(create.size())));
    CHECK(!output);
}

void flush_exception_stops_before_next_command() {
    std::istringstream input(create + get_status);
    FlushFailBuffer buffer;
    std::ostream output(&buffer);
    output.exceptions(std::ios::badbit | std::ios::failbit);
    std::ostringstream errors;
    CHECK(run_memory(input, output, errors, 100) != 0);
    // A flush failure may occur after bytes reach the underlying stream.
    // The host may not process another command or claim rollback.
    CHECK(buffer.str() == create_response);
    CHECK(!errors.str().empty());
    CHECK(input.tellg() == std::streampos(static_cast<std::streamoff>(create.size())));
}

void already_failed_output_and_partial_eof() {
    std::istringstream input(create);
    std::ostringstream output;
    std::ostringstream errors;
    output.setstate(std::ios::badbit);
    CHECK(run_memory(input, output, errors, 100) != 0);
    CHECK(input.tellg() == std::streampos(0));
    CHECK(output.str().empty());

    std::istringstream tail(create.substr(0, create.size() - 1));
    std::ostringstream valid_output;
    std::ostringstream tail_errors;
    CHECK(run_memory(tail, valid_output, tail_errors, 100) != 0);
    CHECK(valid_output.str().empty());
    CHECK(!tail_errors.str().empty());
}
} // namespace

int main() {
    input_failure_stops_partial_command();
    output_failure_stops_before_next_command();
    flush_exception_stops_before_next_command();
    already_failed_output_and_partial_eof();
    std::cout << "memory CLI stream failure scenarios passed\n";
}
