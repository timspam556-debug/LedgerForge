#include <ledgerforge/transport/http_server.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <iostream>
#include <mutex>
#include <stdexcept>
#include <string>

using namespace ledgerforge;
using namespace ledgerforge::transport;

int main(int argc, char** argv) {
    // Test fixture only: no ledger or fabricated APPLIED receipts.
    std::string mode = argc > 1 ? argv[1] : "normal";
    unsigned long port = argc > 2 ? std::stoul(argv[2]) : 0;
    if (port > 65535) return 2;
    std::atomic<unsigned> calls{0};
    std::mutex output_mutex, gate_mutex;
    std::condition_variable gate;
    bool released = false;
    auto print = [&](const std::string& line) {
        std::lock_guard lock(output_mutex);
        std::cout << line << std::endl;
    };
    try {
        LoopbackHttpServer server([&](const Command& cmd) -> HttpReply {
            const auto count = ++calls;
            print("CALL " + std::to_string(count));
            if (mode == "overload") {
                std::unique_lock lock(gate_mutex);
                if (!gate.wait_for(lock, std::chrono::seconds(20), [&] { return released; }))
                    throw std::runtime_error("test gate timeout");
            }
            if (mode == "throw") throw std::runtime_error("synthetic handler exception");
            if (mode == "mismatch") return domain::LedgerInfo{123, 0, 1, 0};
            if (mode == "staged")
                return domain::Decision{domain::Status::account_exists, 1, false, true};
            if (mode == "invalid_status") return domain::Status::applied;
            if (mode == "wrong_create")
                return domain::Decision{domain::Status::insufficient_funds, 1, false, false};
            if (mode == "wrong_transfer")
                return domain::Decision{domain::Status::account_exists, 1, false, false};
            if (mode == "wrong_receipt") {
                const auto& get = std::get<GetOutcome>(cmd);
                return HttpOutcomeReply{
                    domain::Receipt{domain::Mutation{get.request_id, domain::CreateAccount{7}},
                                    domain::Status::insufficient_funds, 1}, 1};
            }
            if (const auto* account = std::get_if<GetAccount>(&cmd))
                return HttpAccountReply{account->account_id == 7 ? std::optional<domain::Amount>(42) :
                                        std::nullopt, 1};
            if (std::holds_alternative<GetOutcome>(cmd)) return HttpOutcomeReply{std::nullopt, 1};
            if (std::holds_alternative<GetStatus>(cmd)) return domain::LedgerInfo{123, 0, 1, 0};
            const auto& mutation = std::get<domain::Mutation>(cmd);
            if (const auto* create = std::get_if<domain::CreateAccount>(&mutation.payload)) {
                if (create->account_id == 11) return domain::Status::busy;
                if (create->account_id == 12) return domain::Status::capacity;
                if (create->account_id == 13) return domain::Status::invalid_request;
                if (create->account_id == 14) return domain::Status::unsupported_version;
                // Synthetic typed rejection used strictly to exercise mapping.
                if (create->account_id == 15)
                    return domain::Decision{domain::Status::account_exists, 1, false, false};
                if (create->account_id == 16)
                    return domain::Decision{domain::Status::id_conflict, 1, false, false};
            }
            return domain::Status::unavailable;
        });
        print("PORT " + std::to_string(server.start(static_cast<std::uint16_t>(port))));
        if (mode == "one_shot") {
            try {
                (void)server.start();
                throw std::runtime_error("second start accepted");
            } catch (const std::logic_error&) {
                print("ONE_SHOT");
            }
        }
        std::string line;
        while (std::getline(std::cin, line)) {
            if (line == "count") print("COUNT " + std::to_string(calls.load()));
            else if (line == "release") {
                {
                    std::lock_guard lock(gate_mutex);
                    released = true;
                }
                gate.notify_all();
                print("RELEASED");
            } else if (line == "stop") break;
        }
        {
            std::lock_guard lock(gate_mutex);
            released = true;
        }
        gate.notify_all();
        server.stop_and_join();
        server.stop_and_join();
        print("DONE " + std::to_string(calls.load()) + " " + (server.fatal() ? "fatal" : "clean"));
    } catch (const std::exception& e) {
        std::cerr << "fixture: " << e.what() << '\n';
        return 2;
    }
}
