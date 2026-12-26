#include <ledgerforge/transport/http_command.hpp>
#include <ledgerforge/storage/recovery.hpp>
#include "fault_file_ops.hpp"

#include <array>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <memory>
#include <mutex>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>

namespace ledgerforge::storage {
struct JournalTestAccess {
    static std::unique_ptr<Journal> make(LedgerLock&& lock, std::unique_ptr<FileOps> file,
        JournalLimits limits, const std::filesystem::path& directory) {
        return std::unique_ptr<Journal>(new Journal(std::move(lock), std::move(file), limits, directory));
    }
};
}
namespace ledgerforge::engine {
struct SerialLedgerTestAccess {
    static std::unique_ptr<SerialLedger> make(std::unique_ptr<storage::Journal> journal, domain::Limits limits) {
        auto recovered = storage::RecoveryScanner::recover(*journal, limits);
        auto result = std::unique_ptr<SerialLedger>(new SerialLedger);
        result->adopt_ready(std::move(journal), std::move(recovered.ledger));
        return result;
    }
};
}

namespace {
using namespace ledgerforge;
using namespace engine;
using namespace storage;
using namespace test_support;
using namespace transport;
using namespace std::chrono_literals;
namespace fs = std::filesystem;

void require(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}
domain::RequestId rid(unsigned n) {
    domain::RequestId result{};
    result[0] = static_cast<std::byte>(n);
    return result;
}
struct Instrumented {
    std::shared_ptr<FaultScriptState> plan;
    std::unique_ptr<SerialLedger> serial;
};
Instrumented adopt(const fs::path& dir, std::span<const FaultStep> script = {}) {
    auto plan = std::make_shared<FaultScriptState>(script);
    auto lock = LedgerLock::acquire(dir);
    auto native = std::make_unique<NativeFileOps>(DurableFile::open_existing(dir / "ledger.wal"));
    auto wrapper = std::make_unique<FaultFileOps>(std::move(native), plan);
    auto journal = JournalTestAccess::make(std::move(lock), std::move(wrapper), {}, dir);
    auto serial = SerialLedgerTestAccess::make(std::move(journal), {});
    require(serial->get_status().sequence == 2, "unexpected recovered fixture sequence");
    return {std::move(plan), std::move(serial)};
}

template<class Char>
int run(int argc, Char** argv) {
    if (argc != 3) return 2;
    std::string mode;
    for (Char c : std::basic_string_view<Char>(argv[1])) mode.push_back(static_cast<char>(c));
    if (mode != "barrier" && mode != "cancel" && mode != "failure" && mode != "timeout") return 2;
    fs::path dir(argv[2]);
    try {
        auto init = SerialLedger::initialize(dir, 1000);
        require(init.ledger->submit({rid(1), domain::CreateAccount{7}}).status == domain::Status::applied,
                "fixture create failed");
        require(init.ledger->submit({rid(2), domain::Transfer{0,7,100}}).status == domain::Status::applied,
                "fixture fund failed");
        init.ledger->close();
        dir = fs::canonical(dir);
        auto calibration = adopt(dir);
        const auto baseline = calibration.plan->trace().size();
        calibration.serial->close();

        auto barrier = mode == "failure" ? std::shared_ptr<SyncBarrier>{} :
                       std::make_shared<SyncBarrier>(10s);
        const FaultStep step = mode == "failure" ?
            FaultStep{baseline + 4, FileOp::sync, FaultEffect::after_full, 0,
                      std::make_error_code(std::errc::no_space_on_device), {}} :
            FaultStep{baseline + 4, FileOp::sync, FaultEffect::pause_before_sync, 0, {}, barrier};
        const std::array script{step};
        auto instrumented = adopt(dir, script);
        auto runtime = ConcurrentLedger::start(std::move(instrumented.serial),
                                               ConcurrentLimits{{1,1,2},1,0ms});
        HttpEngineBridge bridge(*runtime, mode == "timeout" ? 1000ms : 5000ms);
        std::mutex output;
        const auto print = [&](const std::string& line) {
            std::lock_guard lock(output);
            std::cout << line << std::endl;
        };
        LoopbackHttpServer server([&](const Command& command) {
            if (!std::holds_alternative<domain::Mutation>(command)) print("READ_ENTER");
            return bridge.handle(command);
        });
        print("PORT " + std::to_string(server.start()));
        std::string line;
        while (std::getline(std::cin, line)) {
            if (line == "barrier") {
                require(barrier && barrier->wait_until_arrived(5s), "barrier never arrived");
                print("BARRIER");
            } else if (line == "queued") {
                const auto until = std::chrono::steady_clock::now() + 3s;
                while (runtime->queue_stats().queued != 1 && std::chrono::steady_clock::now() < until)
                    std::this_thread::sleep_for(5ms);
                require(runtime->queue_stats().queued == 1, "queued command did not enter");
                print("QUEUED");
            } else if (line == "cancel") {
                runtime->request_stop(StopMode::cancel_pending);
                print("CANCELLED");
            } else if (line == "release") {
                require(static_cast<bool>(barrier), "no barrier configured");
                barrier->release();
                print("RELEASED");
            } else if (line == "stop") break;
        }
        // Real owner lifecycle, no callback reentrancy. Release any test
        // barrier before joins so a failure in the test cannot strand I/O.
        if (barrier) barrier->release();
        const auto fatal = [&] {
            return bridge.fatal() || server.fatal() || runtime->state() == RuntimeState::poisoned;
        };
        bool failed = fatal();
        runtime->request_stop(failed ? StopMode::cancel_pending : StopMode::drain);
        server.stop_and_join();
        failed = failed || fatal();
        const auto report = runtime->shutdown(failed ? StopMode::cancel_pending : StopMode::drain);
        require(instrumented.plan->script_complete(), "native fault script did not execute");
        require(!report.close_error, "fixture native close error");
        const auto trace = instrumented.plan->trace();
        require(trace.size() > baseline + 3, "missing actual native sync trace");
        const auto& sync = trace[baseline + 3];
        require(sync.ordinal == baseline + 4 && sync.op == FileOp::sync && sync.delegate_completed,
                "script must prove actual native sync completed");
        if (mode == "failure") {
            require(sync.outcome == TraceOutcome::injected_failure &&
                    sync.scripted_effect == FaultEffect::after_full &&
                    sync.error == std::make_error_code(std::errc::no_space_on_device),
                    "wrong post-native-sync fault evidence");
            require(failed && report.poisoned && report.worker_error, "actual sync failure not latched");
            try {
                std::rethrow_exception(report.worker_error);
            } catch (const std::system_error& error) {
                require(error.code() == std::make_error_code(std::errc::no_space_on_device),
                        "original native fault category lost");
            } catch (...) {
                throw std::runtime_error("unexpected native fault type");
            }
        } else if (mode == "timeout") {
            require(sync.outcome == TraceOutcome::forwarded &&
                    sync.scripted_effect == FaultEffect::pause_before_sync, "wrong timeout sync evidence");
            require(failed && !report.poisoned && !report.worker_error, "timeout classification mismatch");
        } else {
            require(sync.outcome == TraceOutcome::forwarded &&
                    sync.scripted_effect == FaultEffect::pause_before_sync, "wrong barrier sync evidence");
            require(!failed && !report.poisoned && !report.worker_error, "unexpected runtime failure");
        }
        print("DONE " + std::string(failed ? "fatal" : "clean") + " " +
              std::to_string(report.cancelled_pending));
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "http engine fixture: " << e.what() << '\n';
        return 2;
    }
}
} // namespace

#ifdef _WIN32
int wmain(int argc, wchar_t** argv) { return run(argc, argv); }
#else
int main(int argc, char** argv) { return run(argc, argv); }
#endif
