#pragma once  // NOLINT(llvm-header-guard)

#include <cstdint>
#include <functional>
#include <string>
#include <variant>

namespace swarm::initiator {

struct HttpResponse {
    int status = 200;
    std::string content_type{"application/json"};
    std::string body;
};

// HTTP events carry raw body bytes; parsing and validation happen inside the
// dispatcher (on the io_context thread). The `reply` continuation is invoked
// by the dispatcher on the same io thread; it must not block.
struct HttpJoinRequest {
    std::string body;
    std::function<void(HttpResponse)> reply;
};

struct HttpHeartbeatRequest {
    std::string body;
    std::function<void(HttpResponse)> reply;
};

struct TimerExpired {
    std::uint64_t timer_id = 0;
};

struct ProcessExited {
    std::int64_t pid = 0;
    int exit_code = 0;
};

struct ConsoleCommand {
    std::string line;
};

struct ShutdownRequested {};

using Event =
    std::variant<HttpJoinRequest, HttpHeartbeatRequest, TimerExpired, ProcessExited, ConsoleCommand, ShutdownRequested>;

}  // namespace swarm::initiator