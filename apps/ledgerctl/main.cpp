#include "request_file.hpp"
#include "http/http_client.hpp"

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
    std::cerr << "usage: ledgerctl prepare-create --account <id> --out <newfile> [--request-id <32 lowercase hex>]\n"
                 "       ledgerctl prepare-transfer --from <id> --to <id> --amount <units> --out <newfile> [--request-id <32 lowercase hex>]\n"
                 "       ledgerctl emit --request-file <file>\n"
                 "       ledgerctl outcome --request-file <file>\n"
                 "       ledgerctl send-http --request-file <file> --port <1..65535>\n"
                 "       ledgerctl outcome-http --request-file <file> --port <1..65535>\n";
}

bool configure_output() {
#ifdef _WIN32
    if (_setmode(_fileno(stdout), _O_BINARY) == -1) return false;
#else
    if (std::signal(SIGPIPE, SIG_IGN) == SIG_ERR) return false;
#endif
    std::ios::sync_with_stdio(false);
    return true;
}

bool output(std::string_view value) {
    std::cout.write(value.data(), static_cast<std::streamsize>(value.size()));
    std::cout.flush();
    return static_cast<bool>(std::cout);
}

void namespace_caveat(storage::DirectorySyncResult result) {
    if (result == storage::DirectorySyncResult::unsupported_on_windows)
        std::cerr << "ledgerctl: Windows directory namespace barrier unsupported; file flush only\n";
}

template<class Char>
int run(int argc, Char** argv) {
    using View = std::basic_string_view<Char>;
    const auto matches = [](View value, std::string_view ascii) {
        if (value.size() != ascii.size()) return false;
        for (std::size_t i = 0; i < ascii.size(); ++i)
            if (value[i] != static_cast<Char>(ascii[i])) return false;
        return true;
    };
    const auto ascii = [](View value, std::size_t maximum) -> std::optional<std::string> {
        if (value.empty() || value.size() > maximum) return std::nullopt;
        std::string out;
        for (const Char c : value) {
            if (c < static_cast<Char>('0') || c > static_cast<Char>('z')) return std::nullopt;
            out.push_back(static_cast<char>(c));
        }
        return out;
    };
    const auto number = [&](View value) -> std::optional<std::uint64_t> {
        auto text = ascii(value, 19);
        return text ? domain::parse_decimal(*text) : std::nullopt;
    };
    const auto request_id = [&](View value) -> std::optional<domain::RequestId> {
        auto text = ascii(value, 32);
        return text ? domain::parse_request_id(*text) : std::nullopt;
    };
    if (argc < 2) { usage(); return 2; }
    const bool create = matches(argv[1], "prepare-create");
    const bool transfer = matches(argv[1], "prepare-transfer");
    const bool emit = matches(argv[1], "emit");
    const bool outcome = matches(argv[1], "outcome");
    const bool send_http = matches(argv[1], "send-http");
    const bool outcome_http = matches(argv[1], "outcome-http");
    const bool http = send_http || outcome_http;
    if (!configure_output()) {
        std::cerr << "ledgerctl: cannot configure binary output\n";
        return 1;
    }

    if (create || transfer) {
        const int base_argc = create ? 6 : 10;
        if ((argc != base_argc && argc != base_argc + 2) ||
            !matches(argv[base_argc - 2], "--out") || View(argv[base_argc - 1]).empty() ||
            (argc == base_argc + 2 && !matches(argv[base_argc], "--request-id"))) {
            usage(); return 2;
        }
        domain::Mutation mutation{};
        if (create) {
            const auto account = number(argv[3]);
            if (!matches(argv[2], "--account") || !account || *account == 0) {
                usage(); return 2;
            }
            mutation.payload = domain::CreateAccount{*account};
        } else {
            const auto from = number(argv[3]), to = number(argv[5]), amount = number(argv[7]);
            if (!matches(argv[2], "--from") || !matches(argv[4], "--to") ||
                !matches(argv[6], "--amount") || !from || !to || !amount ||
                *from == *to || *amount == 0) {
                usage(); return 2;
            }
            mutation.payload = domain::Transfer{*from, *to, *amount};
        }
        if (argc == base_argc + 2) {
            auto id = request_id(argv[base_argc + 1]);
            if (!id) { usage(); return 2; }
            mutation.request_id = *id;
        } else {
            try {
                mutation.request_id = client::generate_request_id();
            } catch (...) {
                std::cerr << "ledgerctl: OS entropy unavailable; supply an explicit --request-id\n";
                return 1;
            }
        }
        try {
            const auto path = std::filesystem::path(argv[base_argc - 1]);
            const auto sync = client::save_request(path, mutation);
            namespace_caveat(sync);
            if (!output(domain::format_request_id(mutation.request_id) + "\n")) {
                std::cerr << "ledgerctl: ID output failed; saved request file retained, do not prepare a new ID\n";
                return 1;
            }
            return 0;
        } catch (...) {
            std::cerr << "ledgerctl: unable to save new request; any existing or partial file retained, no dispatch\n";
            return 1;
        }
    }

    if ((!emit && !outcome && !http) || argc != (http ? 6 : 4) || !matches(argv[2], "--request-file") ||
        View(argv[3]).empty()) {
        usage(); return 2;
    }
    std::uint16_t port = 0;
    if (http) {
        const auto value = number(argv[5]);
        if (!matches(argv[4], "--port") || !value || *value == 0 || *value > 65535) {
            usage(); return 2;
        }
        port = static_cast<std::uint16_t>(*value);
    }
    try {
        storage::DirectorySyncResult sync{};
        const auto retained = client::load_request(std::filesystem::path(argv[3]), sync);
        namespace_caveat(sync);
        if (http) {
            const auto response = client::send_http(retained, port, outcome_http);
            if (response.kind == client::HttpResultKind::unknown) {
                std::cerr << "ledgerctl: UNKNOWN; retained file unchanged, retry only the same file and request ID\n";
                return 4;
            }
            if (!output(response.json_line)) {
                std::cerr << "ledgerctl: response output failed; retained file unchanged, retry only the same file\n";
                return 4;
            }
            return response.kind == client::HttpResultKind::verified_refusal ? 3 : 0;
        }
        const auto line = emit ? retained.line : client::outcome_line(retained.mutation.request_id);
        if (!output(line)) {
            // The caller may pipe stdout to a host; output failure does not
            // prove that host observed no complete line.
            std::cerr << "ledgerctl: output failed; retained file unchanged, retry only the same file\n";
            return 1;
        }
        return 0;
    } catch (...) {
        std::cerr << "ledgerctl: invalid/unreadable/unsynced retained request; no output, file unchanged\n";
        return 1;
    }
}
} // namespace

#ifdef _WIN32
int wmain(int argc, wchar_t** argv) { return run(argc, argv); }
#else
int main(int argc, char** argv) { return run(argc, argv); }
#endif
