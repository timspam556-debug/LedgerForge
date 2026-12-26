#include "durable_runner.hpp"
#include <ledgerforge/domain/ledger.hpp>
#include <ledgerforge/storage/ledger_lock.hpp>
#include <ledgerforge/storage/recovery.hpp>
#include <csignal>
#include <filesystem>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>

#ifdef _WIN32
#include <cstdio>
#include <fcntl.h>
#include <io.h>
#endif

namespace {
using namespace ledgerforge;

void usage() noexcept {
    std::cerr << "usage: ledgerd init --data-dir <path> --supply <positive integer minor units>\n"
                 "       ledgerd serve --data-dir <path>\n";
}

bool configure_streams() {
#ifdef _WIN32
    if (_setmode(_fileno(stdin), _O_BINARY) == -1 || _setmode(_fileno(stdout), _O_BINARY) == -1) {
        return false;
    }
#else
    if (std::signal(SIGPIPE, SIG_IGN) == SIG_ERR) {
        return false;
    }
#endif
    std::ios::sync_with_stdio(false);
    std::cin.tie(nullptr);
    return true;
}

template<class Char>
int run(int argc, Char** argv) {
    // Match ASCII options without a lossy Windows narrow path conversion.
    using View = std::basic_string_view<Char>;
    const auto matches = [](View value, std::string_view ascii) {
        if (value.size() != ascii.size()) return false;
        for (std::size_t n = 0; n < ascii.size(); ++n) {
            if (value[n] != static_cast<Char>(ascii[n])) return false;
        }
        return true;
    };
    const bool init = argc == 6 && matches(argv[1], "init") &&
        matches(argv[2], "--data-dir") && matches(argv[4], "--supply");
    const bool serve = argc == 4 && matches(argv[1], "serve") &&
        matches(argv[2], "--data-dir");
    if ((!init && !serve) || View(argv[3]).empty()) {
        usage();
        return 2;
    }
    std::optional<domain::Amount> supply;
    if (init) {
        const View raw(argv[5]);
        // Amount <= INT64_MAX requires at most 19 ASCII digits.
        std::string amount;
        if (raw.size() <= 19) {
            for (const Char c : raw) {
                if (c < static_cast<Char>('0') || c > static_cast<Char>('9')) break;
                amount.push_back(static_cast<char>(c));
            }
        }
        if (amount.size() == raw.size()) supply = domain::parse_decimal(amount);
        if (!supply || *supply == 0) {
            usage();
            return 2;
        }
    }
    // argv[3] is a native path; args have been validated before FS effects.
    try {
        if (!configure_streams()) {
            std::cerr << "ledgerd: cannot configure standard streams\n";
            return 1;
        }
        const std::filesystem::path directory(argv[3]);
        if (init) {
            auto result = engine::SerialLedger::initialize(directory, *supply);
            result.ledger->close();
            std::cerr << "ledgerd: ledger initialized\n";
            if (result.ledger_directory_sync == storage::DirectorySyncResult::unsupported_on_windows ||
                result.parent_directory_sync == storage::DirectorySyncResult::unsupported_on_windows) {
                std::cerr << "ledgerd: Windows namespace durability barrier unsupported; "
                             "native file flush contract only\n";
            }
            return 0;
        }
        auto result = engine::SerialLedger::open_existing(directory);
        if (result.repaired_tail) {
            std::cerr << "ledgerd: recovered torn tail: scanned bytes " << result.scanned_size
                      << ", valid bytes " << result.valid_end << '\n';
        }
        const auto rc = durable_cli::run_durable(std::cin, std::cout, std::cerr, *result.ledger);
        try {
            result.ledger->close();
        } catch (...) {
            std::cerr << "ledgerd: close failed; no rollback implied\n";
            return 1;
        }
        return rc;
    } catch (const storage::RecoveryError& error) {
        // RecoveryError reports a sanitized frame offset and reason, never
        // raw WAL bytes, user-supplied paths or request identifiers.
        std::cerr << "ledgerd: " << error.what() << "; existing data not reinitialized\n";
        return 1;
    } catch (const storage::LedgerLockBusy&) {
        std::cerr << "ledgerd: ledger lock is held by another owner\n";
        return 1;
    } catch (...) {
        std::cerr << "ledgerd: initialization or recovery failed; existing data not reinitialized\n";
        return 1;
    }
}
} // namespace

#ifdef _WIN32
int wmain(int argc, wchar_t** argv) {
    return run(argc, argv);
}
#else
int main(int argc, char** argv) {
    return run(argc, argv);
}
#endif
