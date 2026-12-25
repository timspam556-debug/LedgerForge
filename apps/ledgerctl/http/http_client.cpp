#include "http_client.hpp"

#include <httplib.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <initializer_list>
#include <string_view>

namespace ledgerforge::client {
namespace {

using Json = nlohmann::json;
constexpr std::size_t body_limit = 8192;
constexpr auto total_timeout = std::chrono::seconds(10);

bool exact(const Json& json, std::initializer_list<std::string_view> keys) {
    return json.is_object() && json.size() == keys.size() &&
           std::all_of(keys.begin(), keys.end(), [&](auto key) { return json.contains(key); });
}

bool string_is(const Json& json, std::string_view key, std::string_view value) {
    return json.contains(key) && json.at(key).is_string() &&
           json.at(key).get_ref<const std::string&>() == value;
}

std::optional<std::uint64_t> number(const Json& json, std::string_view key) {
    if (!json.contains(key) || !json.at(key).is_string()) return std::nullopt;
    return domain::parse_decimal(json.at(key).get_ref<const std::string&>());
}

bool durable(std::string_view s) {
    return s == "APPLIED" || s == "ACCOUNT_EXISTS" || s == "ACCOUNT_NOT_FOUND" ||
           s == "INSUFFICIENT_FUNDS" || s == "BALANCE_OVERFLOW";
}

bool compatible(const domain::Mutation& m, std::string_view s) {
    if (s == "APPLIED") return true;
    if (std::holds_alternative<domain::CreateAccount>(m.payload)) return s == "ACCOUNT_EXISTS";
    return s == "ACCOUNT_NOT_FOUND" || s == "INSUFFICIENT_FUNDS" || s == "BALANCE_OVERFLOW";
}

HttpResult validate(std::string_view raw, int code, const domain::Mutation& mutation, bool query) {
    if (raw.empty() || raw.find('\0') != std::string_view::npos ||
        raw.starts_with("\xef\xbb\xbf")) return {};
    // Exactly one flat object; reject decoded duplicate keys (including
    // escaped aliases), nested values and malformed/trailing JSON.
    bool invalid = false;
    std::array<std::string, 8> names{};
    std::size_t used = 0;
    auto listener = [&](int depth, Json::parse_event_t event, Json& value) {
        if (event == Json::parse_event_t::array_start ||
            (event == Json::parse_event_t::object_start && depth != 0)) {
            invalid = true; return false;
        }
        if (event == Json::parse_event_t::key) {
            const auto& key = value.get_ref<const std::string&>();
            if (depth != 1 || used == names.size() ||
                std::find(names.begin(), names.begin() + static_cast<std::ptrdiff_t>(used), key) !=
                    names.begin() + static_cast<std::ptrdiff_t>(used)) {
                invalid = true; return false;
            }
            names[used++] = key;
        }
        return true;
    };
    auto json = Json::parse(raw.begin(), raw.end(), listener, false, false);
    if (invalid || !json.is_object() || !json.contains("v") ||
        !json.at("v").is_number_integer() || json.at("v") != 1 ||
        !json.contains("status") || !json.at("status").is_string()) return {};
    const auto& status = json.at("status").get_ref<const std::string&>();
    const auto verified = [&](HttpResultKind kind) { return HttpResult{kind, json.dump() + "\n"}; };
    if (code != 200) {
        if (!exact(json, {"v", "status"})) return {};
        if ((code == 400 && (status == "INVALID_REQUEST" || status == "UNSUPPORTED_VERSION")) ||
            (code == 503 && (status == "BUSY" || status == "UNAVAILABLE")) ||
            (code == 507 && status == "CAPACITY")) return verified(HttpResultKind::verified_refusal);
        return {};
    }
    const auto id = domain::format_request_id(mutation.request_id);
    if (query) {
        const auto observed = number(json, "observed_seq");
        if (!observed) return {};
        if (status == "NOT_FOUND" && exact(json, {"v", "status", "observed_seq"}))
            return verified(HttpResultKind::verified_domain);
        const auto seq = number(json, "commit_seq");
        if (status != "OK" || !exact(json, {"v","status","request_id","outcome","commit_seq","observed_seq"}) ||
            !string_is(json,"request_id",id) || !json.at("outcome").is_string() ||
            !durable(json.at("outcome").get_ref<const std::string&>()) ||
            !seq || *seq == 0 || *seq > *observed) return {};
        // This verifies the ID receipt, not that the stored payload is ours.
        return verified(HttpResultKind::verified_domain);
    }
    const auto seq = number(json, "commit_seq");
    if (!seq || *seq == 0 || !string_is(json,"request_id",id)) return {};
    if (status == "ID_CONFLICT" && exact(json, {"v","status","request_id","commit_seq"}))
        return verified(HttpResultKind::verified_domain);
    if (compatible(mutation, status) && exact(json, {"v","status","request_id","commit_seq","replayed"}) &&
        json.at("replayed").is_boolean()) return verified(HttpResultKind::verified_domain);
    return {};
}

} // namespace

HttpResult send_http(const RetainedRequest& request, std::uint16_t port, bool query) noexcept {
    try {
        if (port == 0) return {};
        const auto deadline = std::chrono::steady_clock::now() + total_timeout;
        const auto timely = [&] { return std::chrono::steady_clock::now() < deadline; };
        httplib::Client http("127.0.0.1", port);
        http.set_address_family(AF_INET);
        http.set_keep_alive(false);
        http.set_follow_location(false);
        http.set_compress(false);
        http.set_decompress(false);
        http.set_connection_timeout(3);
        http.set_read_timeout(7);
        http.set_write_timeout(5);
        http.set_max_timeout(total_timeout);
        http.set_payload_max_length(body_limit);
        httplib::Request wire;
        wire.method = "POST";
        wire.path = "/v1/command";
        wire.set_header("Host", "127.0.0.1:" + std::to_string(port));
        wire.set_header("Content-Type", "application/json");
        wire.set_header("Connection", "close");
        wire.body = query ? outcome_line(request.mutation.request_id) : request.line;
        std::array<char, body_limit> body{};
        std::size_t declared = 0, used = 0;
        bool accepted_headers = false;
        wire.response_handler = [&](const httplib::Response& response) {
            if (!timely() || accepted_headers || response.version != "HTTP/1.1" ||
                (response.status != 200 && response.status != 400 && response.status != 503 && response.status != 507) ||
                response.get_header_value_count("Content-Length") != 1 ||
                response.get_header_value_count("Content-Type") != 1 ||
                response.get_header_value("Content-Type") != "application/json" ||
                response.get_header_value_count("Connection") != 1 ||
                !httplib::detail::case_ignore::equal(response.get_header_value("Connection"), "close") ||
                response.has_header("Transfer-Encoding") || response.has_header("Content-Encoding") ||
                response.has_header("Upgrade") || response.has_header("Location")) return false;
            const auto n = domain::parse_decimal(response.get_header_value("Content-Length"));
            if (!n || *n == 0 || *n > body_limit) return false;
            declared = static_cast<std::size_t>(*n);
            accepted_headers = true;
            return true;
        };
        wire.content_receiver = [&](const char* chunk, std::size_t count,
                std::size_t offset, std::size_t total) {
            if (!timely() || !accepted_headers || offset != used || total != declared ||
                count > declared - used) return false;
            std::copy_n(chunk, count, body.data() + used);
            used += count;
            return true;
        };
        // One fresh client, no auth, proxy, redirects, TLS or retained socket.
        // Never retry automatically, including after a lost response.
        const auto result = http.send(wire);
        if (!result || !timely() || !accepted_headers || used != declared || !result->body.empty()) return {};
        return validate(std::string_view(body.data(), used), result->status, request.mutation, query);
    } catch (...) {
        // After possible dispatch even local allocation/parse errors are
        // ambiguous. No fabricated protocol status or no-effect assertion.
        return {};
    }
}
} // namespace ledgerforge::client
