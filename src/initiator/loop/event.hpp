#pragma once  // NOLINT(llvm-header-guard)

#include <cstdint>
#include <future>
#include <memory>
#include <string>
#include <variant>

namespace swarm::initiator {

// Response payload filled by the dispatcher in the loop thread; read by the
// HTTP worker after waiting on the paired std::future.
struct HttpResponse {
    int         status = 200;
    std::string content_type{"application/json"};
    std::string body;
};

// `response` is filled by the dispatcher (set_value). The HTTP worker waits
// on future.get(). If the client disconnects or the loop shuts down before
// set_value, future.get() throws std::future_error; HTTP handlers must
// catch it and return 503 (or simply drop the connection).
struct HttpJoinRequest {
    std::string                                 body;
    std::shared_ptr<std::promise<HttpResponse>> response;
};

struct HttpHeartbeatRequest {
    std::string                                 body;
    std::shared_ptr<std::promise<HttpResponse>> response;
};

// Posted by TimerService when a deadline elapses. Fires exactly once per
// scheduled timer (unless cancel() was called before the deadline).
struct TimerExpired {
    std::uint64_t timer_id = 0;
};

// Posted by the process-exit watcher (outside this module) when a child exits.
struct ProcessExited {
    std::int64_t pid       = 0;
    int          exit_code = 0;
};

// Posted by the console reader thread. Prints and /status output happen in
// the dispatcher (loop thread), which is the only place that sees state.
struct ConsoleCommand {
    std::string line;
};

struct ShutdownRequested {};

using Event = std::variant<
    HttpJoinRequest,
    HttpHeartbeatRequest,
    TimerExpired,
    ProcessExited,
    ConsoleCommand,
    ShutdownRequested
>;

}  // namespace swarm::initiator