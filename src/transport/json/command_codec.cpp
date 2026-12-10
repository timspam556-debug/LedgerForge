#include <ledgerforge/transport/command_codec.hpp>
#include <nlohmann/json.hpp>

#include <array>
#include <initializer_list>
#include <set>
#include <string>
#include <utility>

namespace ledgerforge::transport {
namespace {

using Json = nlohmann::json;

enum class FieldId : std::size_t { version, operation, request_id, account_id, from, to, amount, count };
enum class ValueKind { missing, string, integer_one, integer_other, other };

struct Field {
    ValueKind kind = ValueKind::missing;
    std::string text;
};

constexpr std::array<std::string_view, static_cast<std::size_t>(FieldId::count)> field_names{
    "v", "op", "request_id", "account_id", "from", "to", "amount"};

std::optional<FieldId> known_field(std::string_view name) noexcept {
    for (std::size_t i = 0; i < field_names.size(); ++i) {
        if (field_names[i] == name) {
            return static_cast<FieldId>(i);
        }
    }
    return std::nullopt;
}

// This SAX handler retains only a flat fixed set of v1 scalar fields and the
// bounded set of decoded keys (needed even for unsupported-version duplicate
// detection). No nested DOM, no coercion, no application-level JSON lexer.
class FlatObjectSax : public Json::json_sax_t {
public:
    bool null() override { return scalar(ValueKind::other); }
    bool boolean(bool) override { return scalar(ValueKind::other); }
    bool number_integer(number_integer_t value) override {
        return scalar(value == 1 ? ValueKind::integer_one : ValueKind::integer_other);
    }
    bool number_unsigned(number_unsigned_t value) override {
        return scalar(value == 1 ? ValueKind::integer_one : ValueKind::integer_other);
    }
    // nlohmann reports fractions, exponents, and integers outside its signed/
    // unsigned integer range through this callback (or a parser overflow
    // error). None are supported by this strict envelope.
    bool number_float(number_float_t, const string_t&) override { return false; }
    bool string(string_t& value) override {
        if (value.find('\0') != string_t::npos || !scalar(ValueKind::string)) {
            return false;
        }
        if (last_field_) {
            fields_[static_cast<std::size_t>(*last_field_)].text = std::move(value);
        }
        return true;
    }
    bool binary(binary_t&) override { return false; }
    bool start_object(std::size_t) override {
        if (started_) {
            return false;
        }
        started_ = true;
        return true;
    }
    bool key(string_t& value) override {
        if (!started_ || ended_ || waiting_ || value.find('\0') != string_t::npos ||
            !keys_.insert(value).second) {
            return false;
        }
        last_field_ = known_field(value);
        waiting_ = true;
        return true;
    }
    bool end_object() override {
        if (!started_ || ended_ || waiting_) {
            return false;
        }
        ended_ = true;
        return true;
    }
    bool start_array(std::size_t) override { return false; }
    bool end_array() override { return false; }
    bool parse_error(std::size_t, const std::string&, const Json::exception&) override {
        return false; // Do not surface/log potentially hostile input or parser diagnostics.
    }

    [[nodiscard]] bool complete() const noexcept { return started_ && ended_; }
    [[nodiscard]] const Field& field(FieldId id) const noexcept {
        return fields_[static_cast<std::size_t>(id)];
    }
    [[nodiscard]] bool exactly(std::initializer_list<FieldId> string_fields) const {
        // Every supported command has integer v plus only these string fields.
        if (keys_.size() != 1U + string_fields.size()) {
            return false;
        }
        for (auto id : string_fields) {
            if (field(id).kind != ValueKind::string) {
                return false;
            }
        }
        return true;
    }

private:
    bool scalar(ValueKind kind) {
        if (!started_ || ended_ || !waiting_) {
            return false;
        }
        if (last_field_) {
            fields_[static_cast<std::size_t>(*last_field_)].kind = kind;
        }
        waiting_ = false;
        return true;
    }

    std::array<Field, field_names.size()> fields_{};
    std::set<std::string> keys_; // Input size bounds all retained keys.
    std::optional<FieldId> last_field_;
    bool started_ = false;
    bool ended_ = false;
    bool waiting_ = false;
};

DecodeResult failure(domain::Status status = domain::Status::invalid_request) {
    return DecodeResult{status, std::nullopt};
}

DecodeResult success(Command command) {
    return DecodeResult{domain::Status::ok, std::move(command)};
}

DecodeResult mutation_command(const domain::Mutation& mutation) {
    if (!domain::valid_mutation(mutation)) {
        return failure();
    }
    return success(mutation);
}

} // namespace

DecodeResult decode_command(std::string_view input) {
    // The pinned JSON parser accepts a raw NUL as EOF in some contexts and
    // permits BOMs. Check the entire supplied byte span, not a C string.
    if (input.empty() || input.size() > command_max_bytes ||
        input.find('\0') != std::string_view::npos ||
        input.starts_with("\xEF\xBB\xBF")) {
        return failure();
    }

    FlatObjectSax handler;
    if (!Json::sax_parse(input.begin(), input.end(), &handler,
                         Json::input_format_t::json, true, false) ||
        !handler.complete()) {
        return failure();
    }

    const auto version = handler.field(FieldId::version).kind;
    if (version == ValueKind::integer_other) {
        return failure(domain::Status::unsupported_version);
    }
    if (version != ValueKind::integer_one ||
        handler.field(FieldId::operation).kind != ValueKind::string) {
        return failure();
    }

    const auto& op = handler.field(FieldId::operation).text;
    const auto& id_text = handler.field(FieldId::request_id).text;
    if (op == "create_account") {
        if (!handler.exactly({FieldId::operation, FieldId::request_id, FieldId::account_id})) {
            return failure();
        }
        const auto rid = domain::parse_request_id(id_text);
        const auto account = domain::parse_decimal(handler.field(FieldId::account_id).text);
        if (!rid || !account) {
            return failure();
        }
        return mutation_command(domain::Mutation{*rid, domain::CreateAccount{*account}});
    }
    if (op == "transfer") {
        if (!handler.exactly({FieldId::operation, FieldId::request_id,
                             FieldId::from, FieldId::to, FieldId::amount})) {
            return failure();
        }
        const auto rid = domain::parse_request_id(id_text);
        const auto from = domain::parse_decimal(handler.field(FieldId::from).text);
        const auto to = domain::parse_decimal(handler.field(FieldId::to).text);
        const auto amount = domain::parse_decimal(handler.field(FieldId::amount).text);
        if (!rid || !from || !to || !amount) {
            return failure();
        }
        return mutation_command(domain::Mutation{*rid, domain::Transfer{*from, *to, *amount}});
    }
    if (op == "get_account") {
        if (!handler.exactly({FieldId::operation, FieldId::account_id})) {
            return failure();
        }
        const auto account = domain::parse_decimal(handler.field(FieldId::account_id).text);
        return account ? success(GetAccount{*account}) : failure();
    }
    if (op == "get_outcome") {
        if (!handler.exactly({FieldId::operation, FieldId::request_id})) {
            return failure();
        }
        const auto rid = domain::parse_request_id(id_text);
        return rid ? success(GetOutcome{*rid}) : failure();
    }
    if (op == "get_status" && handler.exactly({FieldId::operation})) {
        return success(GetStatus{});
    }
    return failure();
}

} // namespace ledgerforge::transport
