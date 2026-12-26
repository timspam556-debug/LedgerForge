#pragma once

#include <ledgerforge/transport/command_codec.hpp>

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <variant>

namespace ledgerforge::transport {

struct HttpAccountReply {
    std::optional<domain::Amount> balance;
    domain::CommitSeq observed_seq;
};
struct HttpOutcomeReply {
    std::optional<domain::Receipt> receipt;
    domain::CommitSeq observed_seq;
};

// Return a response matching the command. Status alone is only a nonterminal
// protocol error; Decision must be a committed terminal decision/conflict,
// with needs_record=false. The transport does not confer durability.
using HttpReply = std::variant<domain::Status, domain::Decision,
                               HttpAccountReply, HttpOutcomeReply,
                               domain::LedgerInfo>;
using HttpCommandHandler = std::function<HttpReply(const Command&)>;

// Educational loopback-only HTTP transport. No ledger/engine is owned here.
// A handler may be invoked concurrently (up to eight workers); it must be
// concurrency-safe, bounded, and must not reenter this server's lifecycle.
// Exceptions or inconsistent replies fail closed, not a rollback assertion.
// Owner-only start/stop/destruction, one lifetime/start, never detached.
class LoopbackHttpServer {
public:
    explicit LoopbackHttpServer(HttpCommandHandler handler);
    ~LoopbackHttpServer();
    LoopbackHttpServer(const LoopbackHttpServer&) = delete;
    LoopbackHttpServer& operator=(const LoopbackHttpServer&) = delete;
    LoopbackHttpServer(LoopbackHttpServer&&) = delete;
    LoopbackHttpServer& operator=(LoopbackHttpServer&&) = delete;

    // Bind only IPv4 127.0.0.1. Zero requests an OS-assigned port.
    // Returns actual port once the listening socket and worker pool are ready.
    // Throws on bind/start failure. Failed start is not retryable on this object.
    [[nodiscard]] std::uint16_t start(std::uint16_t port = 0);
    // Closes admission and listener then joins all workers; already-admitted
    // callbacks may finish. Never call from a callback or concurrently with start.
    void stop_and_join() noexcept;
    [[nodiscard]] bool fatal() const noexcept;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace ledgerforge::transport
