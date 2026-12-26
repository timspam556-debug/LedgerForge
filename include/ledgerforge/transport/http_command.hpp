#pragma once

#include <ledgerforge/engine/concurrent_ledger.hpp>
#include <ledgerforge/transport/http_server.hpp>

#include <atomic>
#include <chrono>
#include <mutex>

namespace ledgerforge::transport {

// Typed bridge to the actual concurrent runtime. The owner must keep the
// runtime alive until all HTTP callbacks are joined. No lifecycle calls from
// callbacks, no synthetic receipt, no assumption of rollback on ambiguity.
class HttpEngineBridge final {
public:
    explicit HttpEngineBridge(engine::ConcurrentLedger& runtime,
        std::chrono::milliseconds mutation_wait = std::chrono::milliseconds{5000});
    HttpEngineBridge(const HttpEngineBridge&) = delete;
    HttpEngineBridge& operator=(const HttpEngineBridge&) = delete;

    [[nodiscard]] HttpReply handle(const Command& command);
    [[nodiscard]] bool fatal() const noexcept { return fatal_.load(); }

private:
    // Under short admission gate; only known clean drain can refuse a read
    // or mutation without entering the runtime. Never wait for I/O under it.
    [[nodiscard]] bool running_locked() const;
    [[nodiscard]] HttpReply submit(const domain::Mutation& mutation);
    [[nodiscard]] HttpReply read(const Command& command);
    void latch_fatal() noexcept;

    engine::ConcurrentLedger& runtime_;
    const std::chrono::milliseconds mutation_wait_;
    mutable std::mutex admission_gate_;
    std::atomic<bool> fatal_{false};
};

} // namespace ledgerforge::transport
