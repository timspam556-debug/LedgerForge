#include <ledgerforge/transport/http_server.hpp>
#include <ledgerforge/transport/response_codec.hpp>
#include <httplib.h>

#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <exception>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

namespace ledgerforge::transport {
namespace {
using domain::Status;
constexpr auto deadline_seconds = std::chrono::seconds(5);
constexpr std::string_view route = "/v1/command";
constexpr std::string_view json_media = "application/json";

static_assert(CPPHTTPLIB_MAX_LINE_LENGTH == 512);
static_assert(CPPHTTPLIB_HEADER_MAX_LENGTH == 512);
static_assert(CPPHTTPLIB_HEADER_MAX_COUNT == 16);
static_assert(CPPHTTPLIB_REQUEST_URI_MAX_LENGTH == 128);
static_assert(CPPHTTPLIB_LISTEN_BACKLOG == 64);

bool ascii_equal(std::string_view a, std::string_view b) noexcept {
    const auto fold = [](char c) {
        return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
    };
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i)
        if (fold(a[i]) != fold(b[i])) return false;
    return true;
}

bool decimal_length(std::string_view value, std::uint64_t& length) noexcept {
    if (value.empty() || value.front() < '1' || value.front() > '9') return false;
    const auto result = std::from_chars(value.data(), value.data()+value.size(), length, 10);
    return result.ec == std::errc{} && result.ptr == value.data()+value.size();
}

int nonterminal_http(Status status) {
    switch (status) {
    case Status::invalid_request:
    case Status::unsupported_version: return 400;
    case Status::busy:
    case Status::unavailable: return 503;
    case Status::capacity: return 507;
    default: throw std::invalid_argument("HTTP transient reply must be nonterminal");
    }
}

void protocol_error(httplib::Response& response, Status status, int http_status) {
    response.status = http_status;
    response.set_content(encode_error(status), std::string(json_media));
}

bool compatible_terminal(const domain::Mutation& mutation, Status status) noexcept {
    if (status == Status::applied) return true;
    if (std::holds_alternative<domain::CreateAccount>(mutation.payload))
        return status == Status::account_exists;
    return status == Status::account_not_found || status == Status::insufficient_funds ||
           status == Status::balance_overflow;
}

void reply(httplib::Response& response, const Command& command, const HttpReply& value) {
    int code = 200;
    std::string encoded;
    if (const auto* error = std::get_if<Status>(&value)) {
        code = nonterminal_http(*error);
        encoded = encode_error(*error);
    } else if (const auto* decision = std::get_if<domain::Decision>(&value)) {
        const auto* mutation = std::get_if<domain::Mutation>(&command);
        if (!mutation || decision->needs_record ||
            (!compatible_terminal(*mutation, decision->status) && decision->status != Status::id_conflict))
            throw std::invalid_argument("HTTP uncommitted or mismatched mutation reply");
        encoded = encode_mutation_response(mutation->request_id, *decision);
    } else if (const auto* account = std::get_if<HttpAccountReply>(&value)) {
        const auto* request = std::get_if<GetAccount>(&command);
        if (!request) throw std::invalid_argument("HTTP account reply mismatches request");
        encoded = encode_account_response(request->account_id, account->balance, account->observed_seq);
    } else if (const auto* outcome = std::get_if<HttpOutcomeReply>(&value)) {
        const auto* request = std::get_if<GetOutcome>(&command);
        if (!request || (outcome->receipt &&
             (outcome->receipt->mutation.request_id != request->request_id ||
              !compatible_terminal(outcome->receipt->mutation, outcome->receipt->status))))
            throw std::invalid_argument("HTTP outcome reply mismatches request");
        encoded = encode_outcome_response(request->request_id, outcome->receipt, outcome->observed_seq);
    } else {
        const auto* info = std::get_if<domain::LedgerInfo>(&value);
        if (!info || !std::holds_alternative<GetStatus>(command))
            throw std::invalid_argument("HTTP status reply mismatches request");
        encoded = encode_status_response(*info);
    }
    response.status = code;
    response.set_content(std::move(encoded), std::string(json_media));
}
} // namespace

class LoopbackHttpServer::Impl {
    enum class Admission { closed, open, fatal };
public:
    explicit Impl(HttpCommandHandler handler) : handler_(std::move(handler)) {
        if (!handler_) throw std::invalid_argument("HTTP command handler is required");
        server_.set_address_family(AF_INET)
            .set_keep_alive_max_count(1)
            .set_keep_alive_timeout(5)
            .set_keep_alive_parking(false)
            .set_read_timeout(5, 0)
            .set_write_timeout(5, 0)
            .set_payload_max_length(command_max_bytes)
            .set_compress(false)
            .set_static_file_compression(false);
        server_.set_default_headers({{"Cache-Control", "no-store"}});
        // Vendor defaults allow SO_REUSEPORT (POSIX) or SO_REUSEADDR (Windows).
        // Neither is acceptable for concurrent listeners on our fixed endpoint.
        server_.set_socket_options([this](auto sock) {
#ifdef _WIN32
            socket_options_ok_ = httplib::set_socket_opt(sock, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, 1);
#else
            socket_options_ok_ = httplib::set_socket_opt(sock, SOL_SOCKET, SO_REUSEADDR, 1);
#endif
        });
        server_.new_task_queue = [this]() -> httplib::TaskQueue* {
            // Fixed eight workers, 55 queued requests, at most one descriptor
            // in the listener before enqueue/reject: <=64 accepted sockets.
            auto pool = std::make_unique<httplib::ThreadPool>(8, 8, 55);
            {
                std::lock_guard lock(start_mutex_);
                ready_ = true;
            }
            start_cv_.notify_one();
            return pool.release();
        };
        server_.set_expect_100_continue_handler([](const httplib::Request&, httplib::Response& res) {
            protocol_error(res, Status::invalid_request, 400);
            return 400;
        });
        server_.set_pre_routing_handler([this](const httplib::Request& req, httplib::Response& res) {
            return check_headers(req, res);
        });
        server_.Post(std::string(route), [this](const httplib::Request& req, httplib::Response& res,
                                               const httplib::ContentReader& reader) {
            execute(req, res, reader);
        });
    }

    ~Impl() { stop_and_join(); }

    std::uint16_t start(std::uint16_t port) {
        if (attempted_) throw std::logic_error("HTTP server is single-use");
        attempted_ = true;
        const auto actual = port == 0 ? server_.bind_to_any_port("127.0.0.1") :
                           (server_.bind_to_port("127.0.0.1", port) ? static_cast<int>(port) : -1);
        if (actual <= 0 || actual > 65535 || !socket_options_ok_) {
            server_.stop();
            throw std::runtime_error("HTTP loopback bind failed");
        }
        host_ = "127.0.0.1:" + std::to_string(actual);
        admission_.store(Admission::open);
        try {
            listener_ = std::thread([this] { serve(); });
            std::unique_lock lock(start_mutex_);
            if (!start_cv_.wait_for(lock, deadline_seconds, [this] { return ready_ || ended_; }) ||
                !ready_ || ended_) {
                auto failure = startup_error_;
                lock.unlock();
                stop_and_join();
                if (failure) std::rethrow_exception(failure);
                throw std::runtime_error("HTTP worker pool did not start");
            }
        } catch (...) {
            stop_and_join();
            throw;
        }
        return static_cast<std::uint16_t>(actual);
    }

    void stop_and_join() noexcept {
        auto expected = Admission::open;
        admission_.compare_exchange_strong(expected, Admission::closed);
        server_.stop(); // pinned library closes listener only, never joins workers here
        if (listener_.joinable()) listener_.join();
    }
    bool fatal() const noexcept { return admission_.load() == Admission::fatal; }

private:
    void serve() noexcept {
        std::exception_ptr error;
        try {
            if (!server_.listen_after_bind() && admission_.load() == Admission::open)
                throw std::runtime_error("HTTP listen failed");
        } catch (...) {
            error = std::current_exception();
        }
        if (admission_.load() == Admission::open) trip_fatal();
        {
            std::lock_guard lock(start_mutex_);
            startup_error_ = std::move(error);
            ended_ = true;
        }
        start_cv_.notify_one();
    }

    void trip_fatal() noexcept {
        admission_.store(Admission::fatal);
        // This is the vendor's close-listener-only primitive, not worker join.
        // The owner will join later. Other already admitted callbacks may finish.
        server_.stop();
    }

    httplib::Server::HandlerResponse check_headers(const httplib::Request& req, httplib::Response& res) {
        using Result = httplib::Server::HandlerResponse;
        const auto bad = [&] {
            protocol_error(res, Status::invalid_request, 400);
            return Result::Handled;
        };
        if (req.version != "HTTP/1.1" || req.method != "POST" || req.target != route ||
            req.remote_addr != "127.0.0.1" || req.local_addr != "127.0.0.1" ||
            req.get_header_value_count("Host") != 1 || req.get_header_value("Host") != host_ ||
            req.get_header_value_count("Content-Type") != 1 ||
            !ascii_equal(req.get_header_value("Content-Type"), json_media) ||
            req.get_header_value_count("Content-Length") != 1 ||
            req.has_header("Origin") || req.has_header("Transfer-Encoding") ||
            req.has_header("Content-Encoding") || req.has_header("Expect") ||
            req.has_header("Upgrade") || req.has_header("Range") ||
            req.get_header_value_count("Connection") > 1)
            return bad();
        if (req.has_header("Connection")) {
            const auto value = req.get_header_value("Connection");
            if (!ascii_equal(value, "close") && !ascii_equal(value, "keep-alive")) return bad();
        }
        std::uint64_t length = 0;
        if (!decimal_length(req.get_header_value("Content-Length"), length)) return bad();
        if (length > command_max_bytes) {
            protocol_error(res, Status::invalid_request, 413);
            return Result::Handled;
        }
        // A stopped/fatal listener must not dispatch another callback. This is
        // a transport close, not an assertion about a previously sent request.
        if (admission_.load() != Admission::open) {
            res.status = 500;
            return Result::Handled;
        }
        return Result::Unhandled;
    }

    void execute(const httplib::Request& req, httplib::Response& res, const httplib::ContentReader& reader) {
        std::uint64_t length = 0;
        if (!decimal_length(req.get_header_value("Content-Length"), length) || length > command_max_bytes) {
            protocol_error(res, Status::invalid_request, 400);
            return;
        }
        std::array<char, command_max_bytes> body{};
        std::size_t size = 0;
        const auto deadline = std::chrono::steady_clock::now() + deadline_seconds;
        const auto ok = reader([&](const char* chunk, std::size_t count) {
            if (std::chrono::steady_clock::now() >= deadline || count > length - size ||
                admission_.load() != Admission::open)
                return false;
            std::memcpy(body.data() + size, chunk, count);
            size += count;
            return true;
        });
        if (!ok || size != length || std::chrono::steady_clock::now() >= deadline) {
            protocol_error(res, Status::invalid_request, 400);
            return;
        }

        const auto decoded = decode_command(std::string_view(body.data(), size));
        if (decoded.status != Status::ok || !decoded.command) {
            protocol_error(res, decoded.status == Status::unsupported_version ?
                           Status::unsupported_version : Status::invalid_request, 400);
            return;
        }
        // This load is the admission linearization point. If it sees open,
        // this callback is already admitted even if a concurrent fatal/stop
        // closes admission before it returns. No lock is held during callback.
        if (admission_.load() != Admission::open) {
            res.status = 500;
            return;
        }
        try {
            reply(res, *decoded.command, handler_(*decoded.command));
        } catch (...) {
            // Never fabricate a safe semantic status after entering the handler.
            trip_fatal();
            res.body.clear();
            res.headers.erase("Content-Type");
            res.status = 500;
        }
    }

    HttpCommandHandler handler_;
    httplib::Server server_;
    std::atomic<Admission> admission_{Admission::closed};
    std::thread listener_;
    std::mutex start_mutex_;
    std::condition_variable start_cv_;
    std::exception_ptr startup_error_;
    bool attempted_ = false, socket_options_ok_ = false, ready_ = false, ended_ = false;
    std::string host_;
};

LoopbackHttpServer::LoopbackHttpServer(HttpCommandHandler handler)
    : impl_(std::make_unique<Impl>(std::move(handler))) {}
LoopbackHttpServer::~LoopbackHttpServer() = default;
std::uint16_t LoopbackHttpServer::start(std::uint16_t port) { return impl_->start(port); }
void LoopbackHttpServer::stop_and_join() noexcept { impl_->stop_and_join(); }
bool LoopbackHttpServer::fatal() const noexcept { return impl_->fatal(); }

} // namespace ledgerforge::transport
