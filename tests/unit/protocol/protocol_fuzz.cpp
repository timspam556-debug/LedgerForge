#include <ledgerforge/transport/command_codec.hpp>

#include <cstdlib>
#include <iostream>
#include <random>
#include <string>
#include <variant>

using namespace ledgerforge;
using namespace ledgerforge::transport;
using domain::Status;

namespace {
std::uint64_t current_seed = 0;
std::size_t iteration = 0;
#define CHECK(...) do { \
    if (!(__VA_ARGS__)) { \
        std::cerr << "seed=" << current_seed << " iteration=" << iteration \
                  << " line=" << __LINE__ << ": " #__VA_ARGS__ << '\n'; \
        std::exit(1); \
    } \
} while (false)

void check_contract(const DecodeResult& result) {
    CHECK(result.status == Status::ok || result.status == Status::invalid_request ||
          result.status == Status::unsupported_version);
    CHECK((result.status == Status::ok) == static_cast<bool>(result.command));
    if (result.command) {
        if (const auto* mutation = std::get_if<domain::Mutation>(&*result.command)) {
            CHECK(domain::valid_mutation(*mutation));
        } else if (const auto* get = std::get_if<GetAccount>(&*result.command)) {
            CHECK(get->account_id <= domain::max_value);
        } else if (const auto* outcome = std::get_if<GetOutcome>(&*result.command)) {
            CHECK(domain::valid_request_id(outcome->request_id));
        }
    }
}

void trial(std::uint64_t seed) {
    current_seed = seed;
    std::mt19937_64 rng(seed);
    constexpr std::string_view baseline = R"({"v":1,"op":"get_status"})";
    for (iteration = 0; iteration < 1'000; ++iteration) {
        // Arbitrary bytes (including exact input bound), then localized
        // corruptions of valid documents to reach deeper parser states.
        const std::size_t length = iteration % 37 == 0 ? command_max_bytes :
                                   static_cast<std::size_t>(rng() % 256U);
        std::string random(length, '\0');
        for (auto& byte : random) {
            byte = static_cast<char>(static_cast<unsigned char>(rng() % 256U));
        }
        check_contract(decode_command(random));

        std::string mutated(baseline);
        const auto pos = static_cast<std::size_t>(rng() % (mutated.size() + 1U));
        mutated.insert(pos, 1U, static_cast<char>(static_cast<unsigned char>(rng() % 256U)));
        check_contract(decode_command(mutated));

        // Force the parser's raw-NUL EOF hazard and strict trailing handling.
        mutated.assign(baseline);
        mutated.push_back('\0');
        mutated += random;
        CHECK(decode_command(mutated).status == Status::invalid_request);
        mutated.assign(baseline);
        mutated += "#";
        mutated += random;
        CHECK(decode_command(mutated).status == Status::invalid_request);

        // Independent canonical command text -> typed DTO round trip.
        domain::RequestId rid{};
        for (auto& byte : rid) {
            byte = static_cast<std::byte>(rng() % 256U);
        }
        rid.back() = std::byte{1};
        const auto request = domain::format_request_id(rid);
        const auto account = rng() % domain::max_value + 1U;
        const auto amount = rng() % domain::max_value + 1U;
        const auto create = std::string("{\"op\":\"create_account\",\"request_id\":\"") +
                            request + "\",\"account_id\":\"" + std::to_string(account) + "\",\"v\":1}";
        const auto create_decoded = decode_command(create);
        CHECK(create_decoded.status == Status::ok);
        CHECK(create_decoded.command ==
              Command{domain::Mutation{rid, domain::CreateAccount{account}}});
        const auto transfer = std::string("{\"v\":1,\"op\":\"transfer\",\"request_id\":\"") +
                              request + "\",\"from\":\"0\",\"to\":\"" +
                              std::to_string(account) + "\",\"amount\":\"" +
                              std::to_string(amount) + "\"}";
        const auto transfer_decoded = decode_command(transfer);
        CHECK(transfer_decoded.status == Status::ok);
        CHECK(transfer_decoded.command ==
              Command{domain::Mutation{rid, domain::Transfer{0, account, amount}}});
    }
}
} // namespace

int main() {
    for (std::uint64_t seed = 1; seed <= 8; ++seed) {
        trial(seed);
    }
    std::cout << "protocol fuzz: 8 seeds x 1000 iterations, 6 decode inputs each\n";
}
