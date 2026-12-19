#pragma once  // NOLINT(llvm-header-guard)

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "types/types.hpp"

namespace swarm::initiator {

namespace dispatcher {
class ChatEventSink;
}

struct HttpResponse {
    int status = 200;
    std::string content_type{"application/json"};
    std::vector<std::pair<std::string, std::string>> headers;
    std::string body;
};

// HTTP events carry raw body bytes and transport headers; parsing and
// validation happen inside the HTTP application layer on the io_context
// thread. The `reply` continuation is invoked on the same io thread and must
// not block.
struct HttpAgentJoinRequest {
    std::string body;
    std::string protocol_version;
    std::string content_type;
    std::function<void(HttpResponse)> reply;
};

struct HttpAgentHeartbeatRequest {
    std::string body;
    std::string authorization;
    std::string protocol_version;
    std::string content_type;
    std::function<void(HttpResponse)> reply;
};

struct HttpAgentLeaveRequest {
    std::string body;
    std::string protocol_version;
    std::string content_type;
    std::function<void(HttpResponse)> reply;
};

struct HttpGetStateRequest {
    std::function<void(HttpResponse)> reply;
};

struct HttpChatSubmitRequest {
    std::string body;
    std::function<void(HttpResponse)> reply;
};

struct HttpChatCancelRequest {
    std::string request_id_text;
    std::function<void(HttpResponse)> reply;
};

struct HttpContextEstimateRequest {
    std::string body;
    std::function<void(HttpResponse)> reply;
};

struct HttpChatEventsPrecheckRequest {
    std::string request_id_text;
    std::function<void(HttpResponse)> reply;
};

struct HttpChatAttachRequest {
    std::string request_id_text;
    std::shared_ptr<dispatcher::ChatEventSink> sink;
    std::uint64_t attach_epoch = 0;
    std::function<void(HttpResponse)> reply;
};

struct HttpChatStreamDisconnected {
    std::string request_id_text;
    std::uint64_t attach_epoch = 0;
};

struct TimerExpired {
    std::uint64_t timer_id = 0;
    types::DeploymentId deployment_id = 0;  // Added to allow autopilot to ignore stale timers after rebuild/cancel
};

// Unexpected termination of a managed child process (for example, the
// engine). Expected stops do not produce this event. deployment_id and
// error_code fence stale notifications and carry the classified failure.
struct ProcessExited {
    std::int64_t pid = 0;
    int exit_code = 0;
    types::DeploymentId deployment_id = 0;
    types::ErrorCode error_code = types::ErrorCode::EngineCrashed;
};

struct ConsoleCommand {
    std::string line;
};

struct ShutdownRequested {};

struct LeaveTimeout {
    std::string node_id;
};

struct NodeLivenessCheck {};

using Event =
    std::variant<HttpAgentJoinRequest, HttpAgentHeartbeatRequest, HttpAgentLeaveRequest, HttpGetStateRequest,
                 HttpChatSubmitRequest, HttpChatCancelRequest, HttpContextEstimateRequest,
                 HttpChatEventsPrecheckRequest, HttpChatAttachRequest, HttpChatStreamDisconnected, TimerExpired,
                 ProcessExited, ConsoleCommand, ShutdownRequested, LeaveTimeout, NodeLivenessCheck>;

}  // namespace swarm::initiator
