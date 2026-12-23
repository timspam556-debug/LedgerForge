#pragma once

#include "../request_file.hpp"

#include <cstdint>
#include <string>

namespace ledgerforge::client {

enum class HttpResultKind { verified_domain, verified_refusal, unknown };
struct HttpResult {
    HttpResultKind kind = HttpResultKind::unknown;
    std::string json_line;
};

// One loopback POST only. The caller must have loaded and reaffirmed the
// retained request file first. UNKNOWN is not a no-effect decision.
[[nodiscard]] HttpResult send_http(const RetainedRequest& request,
    std::uint16_t port, bool outcome_query) noexcept;

} // namespace ledgerforge::client
