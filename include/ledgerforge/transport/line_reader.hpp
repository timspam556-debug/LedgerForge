#pragma once

#include <ledgerforge/transport/command_codec.hpp>

#include <array>
#include <istream>
#include <string_view>

namespace ledgerforge::transport {

enum class LineKind {
    line,        // A complete LF-terminated frame, possibly empty.
    oversized,   // A complete frame exceeded command_max_bytes.
    clean_eof,   // No bytes since the preceding LF.
    partial_eof, // Bytes without a terminating LF; do not execute or reply.
    io_error,    // Read failure, distinct from a normal EOF.
};

struct LineFrame {
    LineKind kind;
    // Only line frames carry bytes, excluding LF. The reader owns this view;
    // consume it before next() or before destroying the reader.
    std::string_view payload;
};

// Fixed-capacity LF framer. Count every raw byte (including CR or NUL).
// Discard oversized frames until LF; never retain unbounded fragments. Codec
// validates the contents; only this layer decides if the LF frame is complete.
class LineReader {
public:
    [[nodiscard]] LineFrame next(std::istream& input);

private:
    std::array<char, command_max_bytes> buffer_{};
};

} // namespace ledgerforge::transport
