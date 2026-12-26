#include <ledgerforge/transport/command_codec.hpp>
#include <ledgerforge/transport/response_codec.hpp>

#include <cstdlib>
#include <iostream>
#include <source_location>
#include <stdexcept>
#include <string>
#include <string_view>

using namespace ledgerforge;
using namespace ledgerforge::transport;
using domain::Status;

namespace {
#define CHECK(...) do { \
    if (!(__VA_ARGS__)) { \
        std::cerr << __FILE__ << ':' << __LINE__ << ": " #__VA_ARGS__ << '\n'; \
        std::exit(1); \
    } \
} while (false)

constexpr std::string_view request = "0123456789abcdef0011223344556677";
constexpr std::string_view status_command = R"({"v":1,"op":"get_status"})";
const auto rid = *domain::parse_request_id(request);

template <typename T>
void valid(std::string_view text, const T& expected) {
    const auto decoded = decode_command(text);
    CHECK(decoded.status == Status::ok);
    CHECK(decoded.command == Command{expected});
}

void denied(std::string_view text, Status status = Status::invalid_request) {
    const auto decoded = decode_command(text);
    if (decoded.status != status || decoded.command) {
        std::cerr << "unexpected status " << domain::status_name(decoded.status)
                  << " expected " << domain::status_name(status) << " length=" << text.size() << '\n';
        std::exit(1);
    }
}

template <typename F>
void must_throw(F&& call, const std::source_location& loc = std::source_location::current()) {
    bool thrown = false;
    try {
        (void)call();
    } catch (const std::invalid_argument&) {
        thrown = true;
    }
    if (!thrown) {
        std::cerr << loc.file_name() << ':' << loc.line() << ": invalid DTO was accepted\n";
        std::exit(1);
    }
}

void valid_requests() {
    valid(status_command, GetStatus{});
    valid(" \r\n\t { \"op\" : \"get_status\", \"v\": 1 } \t", GetStatus{});
    valid(R"({"\u0076":1,"op":"get_\u0073tatus"})", GetStatus{});
    valid(R"({"op":"get_account","v":1,"account_id":"0"})", GetAccount{0});
    valid(R"({"v":1,"op":"get_account","account_id":"9223372036854775807"})",
          GetAccount{domain::max_value});
    valid(R"({"v":1,"op":"get_outcome","request_id":"0123456789abcdef0011223344556677"})",
          GetOutcome{rid});
    valid(R"({"v":1,"op":"get_outcome","request_id":"\u0030123456789abcdef0011223344556677"})",
          GetOutcome{rid});
    valid(R"({"v":1,"op":"create_account","request_id":"0123456789abcdef0011223344556677","account_id":"9223372036854775807"})",
          domain::Mutation{rid, domain::CreateAccount{domain::max_value}});
    valid(R"({"amount":"9223372036854775807","to":"0","from":"9223372036854775807","request_id":"0123456789abcdef0011223344556677","op":"transfer","v":1})",
          domain::Mutation{rid, domain::Transfer{domain::max_value, 0, domain::max_value}});
    valid(R"({"v":1,"op":"transfer","request_id":"0123456789abcdef0011223344556677","from":"0","to":"42","amount":"12"})",
          domain::Mutation{rid, domain::Transfer{0, 42, 12}});
}

void version_precedence() {
    for (const auto text : {
        R"({"v":0})", R"({"v":2,"op":false})", R"({"future":"value","v":2})",
        R"({"v":-0,"future":null})", R"({"v":-1})",
        R"({"v":-9223372036854775808})", R"({"v":18446744073709551615})",
        R"({"op":"nonexistent_operation","v":2,"future":true,"n":0})",
        R"({"v":2,"op":"create_account","account_id":"000","extra":"unknown"})",
        R"({"v":2,"future":"\uD834\uDD1E"})"}) {
        denied(text, Status::unsupported_version);
    }
    for (const auto text : {
        R"({"v":18446744073709551616})", R"({"v":-9223372036854775809})",
        R"({"v":9223372036854775808111111111111111111111111111111111111111})",
        R"({"v":1.0})", R"({"v":1e0})", R"({"v":2.5})", R"({"v":"1"})",
        R"({"v":null})", R"({"v":true})", R"({"v":false})", R"({"v":01})",
        R"({"v":+1})", R"({"v":2,"future":1.1})",
        R"({"v":2,"future":1e0})", R"({"v":2,"future":18446744073709551616})",
        R"({"op":"get_status"})", R"({"v":2,"v":1})",
        R"({"v":2,"\u0076":1})", R"({"v":2,"future":"x","\u0066uture":"y"})",
        R"({"v":2,"future":[]})", R"({"future":{},"v":2})",
        R"({"v":2,"future":"\u0000"})", R"({"v":2,"\u0000":"x"})",
        R"({"v":2,"future":"\uD800"})", R"({"v":2,"future":"\uDC00"})",
        R"({"v":2}junk)", R"({"v":2,})", R"({"v":2)"} ) {
        denied(text);
    }
}

void strict_v1_schema() {
    for (const auto text : {
        R"({})", R"({"v":1})", R"({"v":1,"op":false})",
        R"({"v":1,"op":"GET_STATUS"})", R"({"v":1,"op":"get_status","amount":"1"})",
        R"({"v":1,"op":"get_status","x":false})", R"({"v":1,"op":"get_status","op":"get_status"})",
        R"({"v":1,"op":"get_status","\u006fp":"get_status"})",
        R"({"v":1,"op":"get_account"})", R"({"v":1,"op":"get_account","account_id":0})",
        R"({"v":1,"op":"get_account","account_id":null})",
        R"({"v":1,"op":"get_account","account_id":"00"})",
        R"({"v":1,"op":"get_account","account_id":"+1"})",
        R"({"v":1,"op":"get_account","account_id":"-1"})",
        R"({"v":1,"op":"get_account","account_id":" 1"})",
        R"({"v":1,"op":"get_account","account_id":"1.0"})",
        R"({"v":1,"op":"get_account","account_id":"1e0"})",
        R"({"v":1,"op":"get_account","account_id":"9223372036854775808"})",
        R"({"v":1,"op":"get_account","account_id":"\u0661"})",
        R"({"v":1,"op":"get_outcome","request_id":"00000000000000000000000000000000"})",
        R"({"v":1,"op":"get_outcome","request_id":"0123456789ABCDEF0011223344556677"})",
        R"({"v":1,"op":"get_outcome","request_id":"0123456789abcdef001122334455667g"})",
        R"({"v":1,"op":"get_outcome","request_id":"0123456789abcdef001122334455667"})",
        R"({"v":1,"op":"get_outcome","request_id":"0123456789abcdef00112233445566770"})",
        R"({"v":1,"op":"get_status","request_id":"0123456789abcdef0011223344556677"})",
        R"({"v":1,"op":"create_account","request_id":"0123456789abcdef0011223344556677","account_id":"0"})",
        R"({"v":1,"op":"create_account","request_id":"0123456789abcdef0011223344556677","account_id":"1","from":"0"})",
        R"({"v":1,"op":"transfer","request_id":"0123456789abcdef0011223344556677","from":"1","to":"1","amount":"1"})",
        R"({"v":1,"op":"transfer","request_id":"0123456789abcdef0011223344556677","from":"0","to":"1","amount":"0"})",
        R"({"v":1,"op":"transfer","request_id":"0123456789abcdef0011223344556677","from":"0","to":"1","amount":"9223372036854775808"})",
        R"({"v":1,"op":"transfer","request_id":"0123456789abcdef0011223344556677","from":"0","to":"1"})",
        R"({"v":1,"op":"transfer","request_id":"0123456789abcdef0011223344556677","from":"0","to":"1","amount":1})"}) {
        denied(text);
    }
}

void malformed_bytes_and_limits() {
    for (const auto text : {"", " ", "[]", "true", "1", "\"x\"",
                            "{", "{}", "{\"v\":1,\"op\":\"get_status\"",
                            "{\"v\":1,\"op\":\"get_status\",}",
                            "{\"v\":1,\"op\":\"get_status\"}{}",
                            "{\"v\":1,\"op\":\"get_status\"}true",
                            "/*comment*/{\"v\":1,\"op\":\"get_status\"}",
                            "{\"v\":1,\"op\":\"get_status\"}//comment",
                            "{\"v\":1,\"op\":\"get_status\",\"extra\":[]}",
                            "{\"v\":1,\"op\":{\"x\":\"get_status\"}}",
                            "{\"v\":1,\"op\":\"get_\nstatus\"}",
                            "{\"v\":1,\"op\":\"get_\\xstatus\"}"}) {
        denied(text);
    }
    std::string with_nul(status_command);
    with_nul.push_back('\0');
    denied(with_nul);
    with_nul += "junk";
    denied(with_nul);
    const std::string raw_nul = std::string("{\"v\":1,\"op\":\"get_") + '\0' + "status\"}";
    denied(raw_nul);
    denied(std::string("\xEF\xBB\xBF") + std::string(status_command));
    denied(R"({"v":1,"op":"get_\u0000status"})");

    for (const auto bytes : {"\xC0\xAF", "\xED\xA0\x80", "\xF4\x90\x80\x80", "\xE2\x82",
                             "\x80", "\xFF"}) {
        denied(std::string("{\"v\":2,\"future\":\"") + bytes + "\"}");
    }
    // Same malformed UTF-8 in keys must fail too, not silently coerce.
    denied(std::string("{\"v\":2,\"") + "\xC0\xAF" + "\":\"x\"}");
    std::string max_bound(status_command);
    max_bound.resize(command_max_bytes, ' ');
    valid(max_bound, GetStatus{});
    max_bound.push_back(' ');
    denied(max_bound);
    std::string nested = "{\"v\":2,\"future\":" + std::string(2000, '[') +
                         "0" + std::string(2000, ']') + "}";
    denied(nested);
}

void golden_responses() {
    using domain::Decision;
    CHECK(encode_mutation_response(rid, Decision{Status::applied, 2, false, true}) ==
          R"({"v":1,"status":"APPLIED","request_id":"0123456789abcdef0011223344556677","commit_seq":"2","replayed":false})");
    CHECK(encode_mutation_response(rid, Decision{Status::applied, 2, false, false}) ==
          encode_mutation_response(rid, Decision{Status::applied, 2, false, true}));
    CHECK(encode_mutation_response(rid, Decision{Status::insufficient_funds, 3, true, false}) ==
          R"({"v":1,"status":"INSUFFICIENT_FUNDS","request_id":"0123456789abcdef0011223344556677","commit_seq":"3","replayed":true})");
    CHECK(encode_mutation_response(rid, Decision{Status::account_exists, 1, false, true}) ==
          R"({"v":1,"status":"ACCOUNT_EXISTS","request_id":"0123456789abcdef0011223344556677","commit_seq":"1","replayed":false})");
    CHECK(encode_mutation_response(rid, Decision{Status::account_not_found, 4, true, false}) ==
          R"({"v":1,"status":"ACCOUNT_NOT_FOUND","request_id":"0123456789abcdef0011223344556677","commit_seq":"4","replayed":true})");
    CHECK(encode_mutation_response(rid, Decision{Status::balance_overflow, domain::max_value, false, true}) ==
          R"({"v":1,"status":"BALANCE_OVERFLOW","request_id":"0123456789abcdef0011223344556677","commit_seq":"9223372036854775807","replayed":false})");
    CHECK(encode_mutation_response(rid, Decision{Status::id_conflict, 2, false, false}) ==
          R"({"v":1,"status":"ID_CONFLICT","request_id":"0123456789abcdef0011223344556677","commit_seq":"2"})");
    for (const auto status : {Status::invalid_request, Status::busy, Status::capacity,
                              Status::unavailable, Status::unsupported_version}) {
        const auto expected = std::string("{\"v\":1,\"status\":\"") +
                              std::string(domain::status_name(status)) + "\"}";
        CHECK(encode_error(status) == expected);
        CHECK(encode_mutation_response(rid, Decision{status, {}, false, false}) == expected);
    }
    CHECK(encode_account_response(42, 12000, 2) ==
          R"({"v":1,"status":"OK","account_id":"42","balance":"12000","observed_seq":"2"})");
    CHECK(encode_account_response(42, 0, 2) ==
          R"({"v":1,"status":"OK","account_id":"42","balance":"0","observed_seq":"2"})");
    CHECK(encode_account_response(42, std::nullopt, 0) ==
          R"({"v":1,"status":"NOT_FOUND","observed_seq":"0"})");
    CHECK(encode_account_response(0, 100, 0) ==
          R"({"v":1,"status":"OK","account_id":"0","balance":"100","observed_seq":"0"})");
    CHECK(encode_account_response(0, 0, 2) ==
          R"({"v":1,"status":"OK","account_id":"0","balance":"0","observed_seq":"2"})");
    const domain::Receipt receipt{domain::Mutation{rid, domain::Transfer{0, 42, 12000}},
                                  Status::applied, 2};
    CHECK(encode_outcome_response(rid, receipt, 9) ==
          R"({"v":1,"status":"OK","request_id":"0123456789abcdef0011223344556677","outcome":"APPLIED","commit_seq":"2","observed_seq":"9"})");
    CHECK(encode_outcome_response(rid, std::nullopt, 7) ==
          R"({"v":1,"status":"NOT_FOUND","observed_seq":"7"})");
    CHECK(encode_status_response(domain::LedgerInfo{1000000000, 2, 2, 2}) ==
          R"({"v":1,"status":"OK","supply":"1000000000","observed_seq":"2","account_count":"2"})");
    CHECK(encode_status_response(domain::LedgerInfo{domain::max_value, 0, 1, 0}) ==
          R"({"v":1,"status":"OK","supply":"9223372036854775807","observed_seq":"0","account_count":"1"})");
}

void invalid_response_shapes() {
    using domain::Decision;
    must_throw([] { return encode_error(Status::applied); });
    must_throw([] { return encode_error(Status::id_conflict); });
    must_throw([] { return encode_error(Status::ok); });
    must_throw([] { return encode_error(static_cast<Status>(333)); });
    must_throw([] { return encode_mutation_response(rid, Decision{Status::applied, {}, false, true}); });
    must_throw([] { return encode_mutation_response(rid, Decision{Status::applied, 0, false, true}); });
    must_throw([] { return encode_mutation_response(rid, Decision{Status::applied, domain::max_value + 1, false, true}); });
    must_throw([] { return encode_mutation_response({}, Decision{Status::applied, 1, false, true}); });
    must_throw([] { return encode_mutation_response(rid, Decision{Status::applied, 1, true, true}); });
    must_throw([] { return encode_mutation_response(rid, Decision{Status::busy, 1, false, false}); });
    must_throw([] { return encode_mutation_response(rid, Decision{Status::unavailable, {}, true, false}); });
    must_throw([] { return encode_mutation_response(rid, Decision{Status::capacity, {}, false, true}); });
    must_throw([] { return encode_mutation_response(rid, Decision{Status::id_conflict, 1, true, false}); });
    must_throw([] { return encode_mutation_response(rid, Decision{Status::id_conflict, {}, false, false}); });
    must_throw([] { return encode_mutation_response(rid, Decision{Status::id_conflict, 1, false, true}); });
    must_throw([] { return encode_account_response(0, domain::max_value + 1, 0); });
    must_throw([] { return encode_account_response(0, std::nullopt, 0); });
    must_throw([] { return encode_account_response(0, std::nullopt, 2); });
    must_throw([] { return encode_account_response(42, 0, 0); });
    must_throw([] { return encode_account_response(42, 1, 0); });
    must_throw([] { return encode_account_response(0, 0, 0); });
    must_throw([] { return encode_account_response(domain::max_value + 1, 1, 0); });
    must_throw([] { return encode_account_response(0, 1, domain::max_value + 1); });
    must_throw([] { return encode_outcome_response({}, std::nullopt, 1); });
    const domain::Receipt receipt{domain::Mutation{rid, domain::CreateAccount{42}}, Status::applied, 2};
    must_throw([&] { return encode_outcome_response(rid, receipt, 1); });
    auto copy = receipt;
    copy.mutation.request_id[0] = std::byte{2};
    must_throw([&] { return encode_outcome_response(rid, copy, 2); });
    copy = receipt;
    copy.status = Status::busy;
    must_throw([&] { return encode_outcome_response(rid, copy, 2); });
    copy.status = Status::insufficient_funds; // Inapplicable to create.
    must_throw([&] { return encode_outcome_response(rid, copy, 2); });
    copy = receipt;
    copy.sequence = 0;
    must_throw([&] { return encode_outcome_response(rid, copy, 2); });
    copy = receipt;
    copy.mutation.payload = domain::CreateAccount{0};
    must_throw([&] { return encode_outcome_response(rid, copy, 2); });
    for (const auto info : {domain::LedgerInfo{0, 1, 1, 1},
                            domain::LedgerInfo{domain::max_value + 1, 0, 1, 0},
                            domain::LedgerInfo{10, 0, 0, 0},
                            domain::LedgerInfo{10, 2, 1, 0},
                            domain::LedgerInfo{10, 1, 3, 1}}) {
        must_throw([&] { return encode_status_response(info); });
    }
}
} // namespace

int main() {
    valid_requests();
    version_precedence();
    strict_v1_schema();
    malformed_bytes_and_limits();
    golden_responses();
    invalid_response_shapes();
    std::cout << "protocol unit scenarios passed\n";
}
