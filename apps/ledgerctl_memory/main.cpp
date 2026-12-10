#include "memory_runner.hpp"

#include <ledgerforge/domain/ledger.hpp>

#include <csignal>
#include <iostream>
#include <string_view>

#ifdef _WIN32
#include <cstdio>
#include <fcntl.h>
#include <io.h>
#endif

int main(int argc, char** argv) {
    if (argc != 3 || std::string_view(argv[1]) != "--supply") {
        std::cerr << "usage: ledgerctl_memory --supply <positive integer minor units>\n"
                     "memory only; no durable financial state\n";
        return 2;
    }
    const auto supply = ledgerforge::domain::parse_decimal(argv[2]);
    if (!supply || *supply == 0) {
        std::cerr << "ledgerctl_memory: supply must be canonical positive decimal <= INT64_MAX\n";
        return 2;
    }

#ifdef _WIN32
    // Count raw CR/NUL/0x1A bytes and emit exactly LF, rather than allowing
    // the Windows CRT text mode to translate newlines or treat Ctrl-Z as EOF.
    if (_setmode(_fileno(stdin), _O_BINARY) == -1 ||
        _setmode(_fileno(stdout), _O_BINARY) == -1) {
        std::cerr << "ledgerctl_memory: cannot configure binary standard streams\n";
        return 1;
    }
#else
    // POSIX broken pipes should reach ordinary stream failure handling rather
    // than terminating in SIGPIPE before the host can report the failure.
    if (std::signal(SIGPIPE, SIG_IGN) == SIG_ERR) {
        std::cerr << "ledgerctl_memory: cannot configure broken pipe handling\n";
        return 1;
    }
#endif

    try {
        std::ios::sync_with_stdio(false);
        std::cin.tie(nullptr);
        return ledgerforge::memory_cli::run_memory(std::cin, std::cout, std::cerr, *supply);
    } catch (...) {
        std::cerr << "ledgerctl_memory: standard stream initialization failed\n";
        return 1;
    }
}
