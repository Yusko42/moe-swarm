#pragma once  // NOLINT(llvm-header-guard)

#include <cstdint>
#include <functional>
#include <memory>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "dispatcher/chat_dispatcher.hpp"
#include "dispatcher/chat_event.hpp"
#include "dispatcher/chat_request.hpp"
#include "dispatcher/engine_gateway.hpp"
#include "registry/states.hpp"
#include "types/types.hpp"

namespace swarm::initiator::http {

inline constexpr std::string_view kStubToken = "stub-token";
inline constexpr std::string_view kStubSwarmId = "00000000-0000-4000-8000-000000000001";
inline constexpr std::uint32_t kDefaultHeartbeatMs = 1000;
inline constexpr std::uint32_t kDefaultLossTimeoutMs = 3000;

struct EngineInfo {
    std::string commit;
    std::string binary_sha256;
    std::uint32_t ggml_rpc_version = 0;
};

struct JoinRequest {
    std::string node_hw_id;
    std::string hostname;
    EngineInfo engine;
    std::uint64_t ram_bytes = 0;
    std::uint64_t mem_available_bytes = 0;
    std::uint32_t cores = 0;
    std::vector<std::string> flags;
    std::uint64_t mem_bw_Bps = 0;
    std::string listen_iface;
    std::uint16_t rpc_port = 0;
};

struct HeartbeatRequest {
    std::string swarm_id;
    std::string node_id;
    std::uint64_t seq = 0;
    std::uint64_t ts_mono_ns = 0;

    std::optional<RpcState> rpc_state;
    std::optional<std::uint64_t> deployment_id;
    std::optional<std::uint16_t> rpc_port;
    std::optional<int> progress_pct;
    std::optional<std::uint64_t> rpc_memory_current_bytes;

    std::optional<std::uint64_t> memory_used_bytes;
    std::optional<std::uint64_t> memory_limit_bytes;
    std::optional<std::uint64_t> memory_peak_bytes;

    std::optional<std::uint32_t> rtt_us;
    std::optional<std::uint64_t> bandwidth_bps;
    std::optional<double> cpu_score;

    std::optional<std::string> last_error;
    bool last_error_present = false;
    std::vector<CommandResult> command_results;
};

struct LeaveRequest {
    std::string swarm_id;
    std::string node_id;
};

struct DesiredAction {
    std::string action = "noop";
    types::DeploymentId deployment_id = 0;
    std::uint64_t command_id = 0;
    std::optional<types::Bytes> mem_limit_bytes;
    std::optional<std::uint32_t> rpc_mem_mib;
    std::optional<std::uint32_t> threads;
    std::optional<std::uint64_t> deadline_ms;

    DesiredAction() = default;
    // NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
    DesiredAction(std::string action_value, types::DeploymentId deployment, std::uint64_t command = 0)
        : action(std::move(action_value)), deployment_id(deployment), command_id(command) {}
};

struct JoinReply {
    std::string swarm_id;
    std::string node_id;
    std::string token{std::string{kStubToken}};
    std::uint32_t heartbeat_ms = kDefaultHeartbeatMs;
    std::uint32_t loss_timeout_ms = kDefaultLossTimeoutMs;
    DesiredAction desired;
};

struct HeartbeatReply {
    std::uint64_t server_ts_mono_ns = 0;
    std::string node_state{"idle"};
    DesiredAction desired;
    std::vector<std::uint64_t> confirmed_command_ids;
    std::uint32_t next_heartbeat_ms = kDefaultHeartbeatMs;
    std::uint32_t loss_timeout_ms = kDefaultLossTimeoutMs;
};

struct LeaveReply {
    bool requested = true;
};

class AgentBackend {
   public:
    AgentBackend() = default;
    virtual ~AgentBackend() = default;

    AgentBackend(const AgentBackend&) = delete;
    AgentBackend& operator=(const AgentBackend&) = delete;
    AgentBackend(AgentBackend&&) = delete;
    AgentBackend& operator=(AgentBackend&&) = delete;

    [[nodiscard]] virtual JoinReply join(const JoinRequest& request) = 0;
    [[nodiscard]] virtual std::optional<HeartbeatReply> heartbeat(const HeartbeatRequest& request) = 0;
    [[nodiscard]] virtual std::optional<LeaveReply> leave(const LeaveRequest& request) = 0;
};

struct NodeStateEntry {
    std::string name;
    std::string role{"neighbor"};
    double memory_gb = 0.0;
    std::vector<std::uint16_t> layers;
    std::optional<double> rtt_ms;
    std::optional<double> work_share_pct;
    std::string state{"idle"};
};

struct ProgressEntry {
    std::string node_id;
    std::string name;
    int progress_pct = 0;
    std::uint64_t memory_current_bytes = 0;
};

struct SpeedsState {
    std::optional<double> s1_single_pc;
    std::optional<std::string> baseline_mode;
    double predicted_tok_s = 0.0;
    double actual_tok_s = 0.0;
    std::optional<double> last_answer_tok_s;
};

struct QueueState {
    std::uint32_t active = 0;
    std::size_t waiting = 0;
};

struct StateSnapshot {
    std::string state{"idle"};
    std::string model_state{"not_started"};
    bool rebuild_pending = false;
    bool draining = false;
    std::string address;
    std::optional<std::string> deploy_phase;
    std::vector<ProgressEntry> progress;
    std::optional<std::int64_t> eta_ms;
    std::vector<NodeStateEntry> nodes;
    SpeedsState speeds;
    QueueState queue;
};

class ChatBackend {
   public:
    ChatBackend() = default;
    virtual ~ChatBackend() = default;

    ChatBackend(const ChatBackend&) = delete;
    ChatBackend& operator=(const ChatBackend&) = delete;
    ChatBackend(ChatBackend&&) = delete;
    ChatBackend& operator=(ChatBackend&&) = delete;

    [[nodiscard]] virtual dispatcher::SubmitResult submit(dispatcher::ChatRequest request) = 0;
    [[nodiscard]] virtual dispatcher::CancelStatus cancel(types::RequestId id) = 0;
    [[nodiscard]] virtual dispatcher::AttachStatus check_attach(types::RequestId id) = 0;
    [[nodiscard]] virtual dispatcher::AttachStatus attach(types::RequestId id,
                                                          std::shared_ptr<dispatcher::ChatEventSink> sink,
                                                          std::uint64_t attach_epoch) = 0;
    virtual void disconnect(types::RequestId id, std::uint64_t attach_epoch) = 0;
    [[nodiscard]] virtual dispatcher::DispatcherSnapshot snapshot() const = 0;
};

class StateProvider {
   public:
    StateProvider() = default;
    virtual ~StateProvider() = default;

    StateProvider(const StateProvider&) = delete;
    StateProvider& operator=(const StateProvider&) = delete;
    StateProvider(StateProvider&&) = delete;
    StateProvider& operator=(StateProvider&&) = delete;

    [[nodiscard]] virtual StateSnapshot snapshot() const = 0;
};

class ContextEstimator {
   public:
    using EstimateCallback = std::function<void(std::optional<dispatcher::ContextEstimate>, types::ErrorCode)>;

    ContextEstimator() = default;
    virtual ~ContextEstimator() = default;

    ContextEstimator(const ContextEstimator&) = delete;
    ContextEstimator& operator=(const ContextEstimator&) = delete;
    ContextEstimator(ContextEstimator&&) = delete;
    ContextEstimator& operator=(ContextEstimator&&) = delete;

    virtual void estimate(const nlohmann::json& messages, EstimateCallback callback) = 0;
};

struct HttpDependencies {
    std::shared_ptr<AgentBackend> agent;
    std::shared_ptr<ChatBackend> chat;
    std::shared_ptr<StateProvider> state;
    std::shared_ptr<ContextEstimator> context;
};

[[nodiscard]] HttpDependencies make_default_dependencies();

}  // namespace swarm::initiator::http
