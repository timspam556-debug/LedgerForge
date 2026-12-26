#include <ledgerforge/transport/http_command.hpp>
#include <ledgerforge/storage/ledger_lock.hpp>
#include <ledgerforge/storage/recovery.hpp>

#include <atomic>
#include <chrono>
#include <csignal>
#include <filesystem>
#include <iostream>
#include <optional>
#include <string_view>
#include <thread>

namespace {
using namespace ledgerforge;
// Process-directed signals may execute on an HTTP/native worker thread.
static_assert(std::atomic<bool>::is_always_lock_free);
std::atomic<bool> stop_requested{false};
void request_signal_stop(int) noexcept { stop_requested.store(true, std::memory_order_relaxed); }
bool stopping() noexcept { return stop_requested.load(std::memory_order_relaxed); }

bool configure_signals() {
    if (std::signal(SIGINT, request_signal_stop) == SIG_ERR ||
        std::signal(SIGTERM, request_signal_stop) == SIG_ERR) return false;
#ifdef SIGBREAK
    if (std::signal(SIGBREAK, request_signal_stop) == SIG_ERR) return false;
#endif
#ifndef _WIN32
    if (std::signal(SIGPIPE, SIG_IGN) == SIG_ERR) return false;
#endif
    return true;
}

void usage() noexcept {
    std::cerr << "usage: ledgerhttp serve --data-dir <existing path> --port <0..65535>\n";
}

template<class Char>
std::optional<std::uint16_t> parse_port(std::basic_string_view<Char> value) {
    if (value.empty() || value.size() > 5 ||
        (value.size() > 1 && value.front() == static_cast<Char>('0'))) return std::nullopt;
    unsigned n = 0;
    for (const Char c : value) {
        if (c < static_cast<Char>('0') || c > static_cast<Char>('9')) return std::nullopt;
        n = n * 10U + static_cast<unsigned>(c - static_cast<Char>('0'));
    }
    if (n > 65535U) return std::nullopt;
    return static_cast<std::uint16_t>(n);
}

template<class Char>
int run(int argc, Char** argv) {
    using View = std::basic_string_view<Char>;
    const auto matches = [](View value, std::string_view ascii) {
        if (value.size() != ascii.size()) return false;
        for (std::size_t n = 0; n < ascii.size(); ++n)
            if (value[n] != static_cast<Char>(ascii[n])) return false;
        return true;
    };
    if (argc != 6 || !matches(argv[1], "serve") || !matches(argv[2], "--data-dir") ||
        View(argv[3]).empty() || !matches(argv[4], "--port")) {
        usage(); return 2;
    }
    const auto port = parse_port(View(argv[5]));
    if (!port) { usage(); return 2; }
    try {
        if (!configure_signals()) {
            std::cerr << "ledgerhttp: signal setup failed\n"; return 1;
        }
        // Native path and existing-only recovery, never initialize here.
        auto opened = engine::SerialLedger::open_existing(std::filesystem::path(argv[3]));
        if (opened.repaired_tail)
            std::cerr << "ledgerhttp: recovered torn tail: scanned bytes " << opened.scanned_size
                      << ", valid bytes " << opened.valid_end << '\n';
        auto runtime = engine::ConcurrentLedger::start(std::move(opened.ledger));
        transport::HttpEngineBridge bridge(*runtime);
        transport::LoopbackHttpServer server([&bridge](const transport::Command& command) {
            return bridge.handle(command);
        });
        using namespace std::chrono_literals;
        const auto fatal = [&] {
            return bridge.fatal() || server.fatal() ||
                runtime->state() == engine::RuntimeState::poisoned ||
                runtime->state() == engine::RuntimeState::closed;
        };
        if (!stopping()) {
            const auto actual = server.start(*port);
            std::cerr << "LISTENING 127.0.0.1:" << actual << '\n';
            while (!stopping() && !fatal() && runtime->state() == engine::RuntimeState::running)
                std::this_thread::sleep_for(50ms);
        }
        bool failed = fatal() || (!stopping() && runtime->state() != engine::RuntimeState::running);
        runtime->request_stop(failed ? engine::StopMode::cancel_pending : engine::StopMode::drain);
        // Owner-only lifecycle: close/join HTTP while runtime remains alive.
        // Active native sync/read may block; no false hard shutdown deadline.
        server.stop_and_join();
        failed = failed || fatal();
        const auto report = runtime->shutdown(failed ? engine::StopMode::cancel_pending : engine::StopMode::drain);
        if (failed || report.poisoned || report.worker_error || report.close_error || report.grace_expired) {
            std::cerr << "ledgerhttp: stopped after runtime/transport failure; no rollback implied\n";
            return 1;
        }
        std::cerr << "ledgerhttp: stopped\n";
        return 0;
    } catch (const storage::RecoveryError& error) {
        std::cerr << "ledgerhttp: " << error.what() << "; existing data not reinitialized\n";
        return 1;
    } catch (const storage::LedgerLockBusy&) {
        std::cerr << "ledgerhttp: ledger lock is held by another owner\n";
        return 1;
    } catch (...) {
        std::cerr << "ledgerhttp: recovery/startup/shutdown failed; existing data not reinitialized\n";
        return 1;
    }
}
} // namespace

#ifdef _WIN32
int wmain(int argc, wchar_t** argv) { return run(argc, argv); }
#else
int main(int argc, char** argv) { return run(argc, argv); }
#endif
