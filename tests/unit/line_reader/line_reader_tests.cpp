#include <ledgerforge/transport/line_reader.hpp>

#include <cstdlib>
#include <ios>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <streambuf>
#include <string>
#include <utility>

using namespace ledgerforge::transport;

namespace {
#define CHECK(...) do { \
    if (!(__VA_ARGS__)) { \
        std::cerr << __FILE__ << ':' << __LINE__ << ": " #__VA_ARGS__ << '\n'; \
        std::exit(1); \
    } \
} while (false)

void frame(LineReader& reader, std::istream& stream, LineKind kind,
           std::string_view expected = {}) {
    const auto result = reader.next(stream);
    CHECK(result.kind == kind);
    CHECK(result.payload == expected);
}

void lengths_and_recovery() {
    LineReader reader;
    const std::string a(command_max_bytes - 1, 'a');
    const std::string b(command_max_bytes, 'b');
    const std::string over(command_max_bytes + 1, 'c');
    const std::string huge(1U << 20U, 'd');
    std::istringstream input(a + '\n' + b + '\n' + over + '\n' + huge + "\nnext\n\n");
    frame(reader, input, LineKind::line, a);
    frame(reader, input, LineKind::line, b);
    frame(reader, input, LineKind::oversized);
    frame(reader, input, LineKind::oversized);
    frame(reader, input, LineKind::line, "next");
    frame(reader, input, LineKind::line, "");
    frame(reader, input, LineKind::clean_eof);
}

void raw_bytes_and_crlf() {
    LineReader reader;
    const std::string at_cap = std::string(command_max_bytes - 1, 'a') + '\r';
    const std::string overflow = std::string(command_max_bytes, 'b') + '\r';
    const std::string binary{"a\0\x1a" "b", 4};
    std::istringstream input(at_cap + '\n' + overflow + '\n' + binary + "\n\r\n");
    frame(reader, input, LineKind::line, at_cap);
    frame(reader, input, LineKind::oversized);
    frame(reader, input, LineKind::line, binary);
    frame(reader, input, LineKind::line, "\r");
    frame(reader, input, LineKind::clean_eof);
}

void eof_rules() {
    LineReader reader;
    std::istringstream empty;
    frame(reader, empty, LineKind::clean_eof);
    std::istringstream partial("part");
    frame(reader, partial, LineKind::partial_eof);
    std::istringstream full_partial(std::string(command_max_bytes, 'x'));
    frame(reader, full_partial, LineKind::partial_eof);
    std::istringstream overflow_partial(std::string(command_max_bytes + 1, 'x'));
    frame(reader, overflow_partial, LineKind::partial_eof);
    std::istringstream after_complete("ok\npartial");
    frame(reader, after_complete, LineKind::line, "ok");
    frame(reader, after_complete, LineKind::partial_eof);
    std::istringstream after_complete_over("ok\n" + std::string(command_max_bytes + 1, 'x'));
    frame(reader, after_complete_over, LineKind::line, "ok");
    frame(reader, after_complete_over, LineKind::partial_eof);

    std::istringstream throws_at_eof("x");
    throws_at_eof.exceptions(std::ios::failbit | std::ios::badbit);
    frame(reader, throws_at_eof, LineKind::partial_eof);
    std::istringstream throws_clean;
    throws_clean.exceptions(std::ios::failbit | std::ios::badbit);
    frame(reader, throws_clean, LineKind::clean_eof);
}

class FaultBuffer : public std::streambuf {
public:
    explicit FaultBuffer(std::string bytes) : bytes_(std::move(bytes)) {}

protected:
    int_type underflow() override {
        if (position_ == bytes_.size()) {
            throw std::runtime_error("injected streambuf error");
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

void io_failure_is_not_eof() {
    LineReader reader;
    std::istringstream failed("x");
    failed.setstate(std::ios::failbit);
    frame(reader, failed, LineKind::io_error);
    std::istringstream bad_eof;
    bad_eof.setstate(std::ios::badbit | std::ios::eofbit);
    frame(reader, bad_eof, LineKind::io_error);

    FaultBuffer source("ok\npartial");
    std::istream input(&source);
    frame(reader, input, LineKind::line, "ok");
    frame(reader, input, LineKind::io_error);
    CHECK(input.bad());

    FaultBuffer throws_source(std::string(command_max_bytes + 1, 'x'));
    std::istream throws_input(&throws_source);
    throws_input.exceptions(std::ios::badbit);
    frame(reader, throws_input, LineKind::io_error);
    CHECK(throws_input.bad());
}
} // namespace

int main() {
    static_assert(sizeof(LineReader) <= command_max_bytes + 32);
    lengths_and_recovery();
    raw_bytes_and_crlf();
    eof_rules();
    io_failure_is_not_eof();
    std::cout << "bounded LF reader scenarios passed\n";
}
