#include <ledgerforge/transport/line_reader.hpp>

namespace ledgerforge::transport {
namespace {

LineFrame end_of_input(const std::istream& input, bool saw_bytes) {
    // Genuine EOF commonly sets both eofbit and failbit. A bad stream or a
    // failbit without EOF is an I/O failure even if some bytes were buffered.
    if (input.bad() || !input.eof()) {
        return {LineKind::io_error, {}};
    }
    return {saw_bytes ? LineKind::partial_eof : LineKind::clean_eof, {}};
}

} // namespace

LineFrame LineReader::next(std::istream& input) {
    using Traits = std::istream::traits_type;
    std::size_t length = 0;
    bool overflow = false;
    while (true) {
        Traits::int_type ch = Traits::eof();
        try {
            ch = input.get();
        } catch (...) {
            // Streams with exceptions enabled may throw on EOF, or rethrow
            // an underlying streambuf exception after setting badbit. Inspect
            // flags rather than treating an incomplete buffer as a command.
            if (input.bad() || input.fail() || input.eof()) {
                return end_of_input(input, length != 0 || overflow);
            }
            throw;
        }
        if (Traits::eq_int_type(ch, Traits::eof())) {
            return end_of_input(input, length != 0 || overflow);
        }
        const char byte = Traits::to_char_type(ch);
        if (byte == '\n') {
            if (overflow) {
                return {LineKind::oversized, {}};
            }
            return {LineKind::line, std::string_view(buffer_.data(), length)};
        }
        if (length < buffer_.size()) {
            buffer_[length++] = byte;
        } else {
            // Do not count unbounded discarded bytes. The cap remains exact
            // even if the oversize frame never terminates.
            overflow = true;
        }
    }
}

} // namespace ledgerforge::transport
