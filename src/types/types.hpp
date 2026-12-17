#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>
#include <utility>

namespace swarm::types {

// On the wire: UUID v4, 36 characters.
using Uuid = std::array<std::uint8_t, 16>;
using SwarmId = Uuid;
using NodeId = Uuid;
using OperationId = Uuid;
using RequestId = Uuid;

// Machine hash; on the wire: 64 hexadecimal characters.
using NodeHwId = std::array<std::uint8_t, 32>;

// Range checks belong at protocol boundaries.
using DeploymentId = std::uint64_t;    // Monotonic fencing token, strictly below 2^53.
using SequenceNumber = std::uint64_t;  // seq: monotonic per node.
using Attempt = std::uint8_t;          // 1: initial request, 2: the only retry.
using Bytes = std::uint64_t;
using RttUs = std::uint32_t;            // Microseconds; convert to fractional ms for the UI.
using BandwidthBps = std::uint64_t;     // bandwidth_Bps and mem_bw_Bps: bytes per second.
using CpuScore = double;                // Normalized, dimensionless.
using MonoTimestampNs = std::uint64_t;  // ts_mono_ns: monotonic clock, nanoseconds.
using LayerIndex = std::uint16_t;       // [0, block_count); block_count comes from GGUF.
using ContextTokens = std::uint32_t;
using ProtocolVersion = std::uint16_t;

inline constexpr Bytes kGib = Bytes{1} << 30U;  // CLI/UI GB means GiB, not 10^9 bytes.
inline constexpr DeploymentId kMaxDeploymentId = (DeploymentId{1} << 53U) - 1U;
inline constexpr Attempt kMinAttempt = 1;
inline constexpr Attempt kMaxAttempt = 2;
inline constexpr ContextTokens kContextLimit = 8192;
inline constexpr ProtocolVersion kProtocolVersion = 1;

// Values that may exceed the JavaScript safe integer range must be serialized as
// strings. Bytes and counters are JSON numbers within their safe operating range.
// Wall-clock timestamp is a formatted string for logs/UI, not a monotonic scalar.

namespace detail {

template <typename Enum, std::size_t Size>
[[nodiscard]] constexpr std::string_view enum_name(Enum value,
                                                   const std::array<std::pair<Enum, std::string_view>, Size>& entries) {
    for (const auto& [candidate, name] : entries) {
        if (candidate == value) {
            return name;
        }
    }
    return {};
}

template <typename Enum, std::size_t Size>
[[nodiscard]] constexpr std::optional<Enum> enum_value(
    std::string_view name, const std::array<std::pair<Enum, std::string_view>, Size>& entries) {
    for (const auto& [value, candidate] : entries) {
        if (candidate == name) {
            return value;
        }
    }
    return std::nullopt;
}

}  // namespace detail

// Only the string names below are part of the wire contract; enum ordinals are not serialized.
enum class SwarmState : std::uint8_t { Idle, Deploying, Ready, Disbanding, Failed };
enum class ModelState : std::uint8_t { NotStarted, Placing, Ready, Answering, RebuildPending };
enum class DeployPhase : std::uint8_t { Baseline, Measure, Plan, RpcStart, LoadingWeights, Warmup, Verify };
enum class NodeState : std::uint8_t { Joining, Measuring, Idle, Assigned, Leaving, Left, Lost, Rejected };
enum class RpcState : std::uint8_t { Absent, Starting, Loading, Running, Stopping, Stopped, Failed };
enum class Action : std::uint8_t { Noop, Measure, RpcRunning, RpcStopped, LeaveAllowed, Disband };
// Commands requested by the initiator and executed by the agent.
enum class AgentCommand : std::uint8_t { Measure, Prepare, Release, Message, LeaveDone, Disband };
enum class QueueReason : std::uint8_t { Busy, Placing, Rebuild };
enum class DoneReason : std::uint8_t { Eos, ContextLimit, Stopped };
enum class NoticeCode : std::uint8_t { RebuildPending, Rebuilding, WeightsTransfer, NodeLost, SwarmRebuilt };

namespace detail {

inline constexpr std::array<std::pair<SwarmState, std::string_view>, 5> kSwarmStates{{
    {SwarmState::Idle, "idle"},
    {SwarmState::Deploying, "deploying"},
    {SwarmState::Ready, "ready"},
    {SwarmState::Disbanding, "disbanding"},
    {SwarmState::Failed, "failed"},
}};

inline constexpr std::array<std::pair<ModelState, std::string_view>, 5> kModelStates{{
    {ModelState::NotStarted, "not_started"},
    {ModelState::Placing, "placing"},
    {ModelState::Ready, "ready"},
    {ModelState::Answering, "answering"},
    {ModelState::RebuildPending, "rebuild_pending"},
}};

inline constexpr std::array<std::pair<DeployPhase, std::string_view>, 7> kDeployPhases{{
    {DeployPhase::Baseline, "baseline"},
    {DeployPhase::Measure, "measure"},
    {DeployPhase::Plan, "plan"},
    {DeployPhase::RpcStart, "rpc_start"},
    {DeployPhase::LoadingWeights, "loading_weights"},
    {DeployPhase::Warmup, "warmup"},
    {DeployPhase::Verify, "verify"},
}};

inline constexpr std::array<std::pair<NodeState, std::string_view>, 8> kNodeStates{{
    {NodeState::Joining, "joining"},
    {NodeState::Measuring, "measuring"},
    {NodeState::Idle, "idle"},
    {NodeState::Assigned, "assigned"},
    {NodeState::Leaving, "leaving"},
    {NodeState::Left, "left"},
    {NodeState::Lost, "lost"},
    {NodeState::Rejected, "rejected"},
}};

inline constexpr std::array<std::pair<RpcState, std::string_view>, 7> kRpcStates{{
    {RpcState::Absent, "absent"},
    {RpcState::Starting, "starting"},
    {RpcState::Loading, "loading"},
    {RpcState::Running, "running"},
    {RpcState::Stopping, "stopping"},
    {RpcState::Stopped, "stopped"},
    {RpcState::Failed, "failed"},
}};

inline constexpr std::array<std::pair<Action, std::string_view>, 6> kActions{{
    {Action::Noop, "noop"},
    {Action::Measure, "measure"},
    {Action::RpcRunning, "rpc_running"},
    {Action::RpcStopped, "rpc_stopped"},
    {Action::LeaveAllowed, "leave_allowed"},
    {Action::Disband, "disband"},
}};

inline constexpr std::array<std::pair<AgentCommand, std::string_view>, 6> kAgentCommands{{
    {AgentCommand::Measure, "measure"},
    {AgentCommand::Prepare, "prepare"},
    {AgentCommand::Release, "release"},
    {AgentCommand::Message, "message"},
    {AgentCommand::LeaveDone, "leave_done"},
    {AgentCommand::Disband, "disband"},
}};

inline constexpr std::array<std::pair<QueueReason, std::string_view>, 3> kQueueReasons{{
    {QueueReason::Busy, "busy"},
    {QueueReason::Placing, "placing"},
    {QueueReason::Rebuild, "rebuild"},
}};

inline constexpr std::array<std::pair<DoneReason, std::string_view>, 3> kDoneReasons{{
    {DoneReason::Eos, "eos"},
    {DoneReason::ContextLimit, "context_limit"},
    {DoneReason::Stopped, "stopped"},
}};

inline constexpr std::array<std::pair<NoticeCode, std::string_view>, 5> kNoticeCodes{{
    {NoticeCode::RebuildPending, "rebuild_pending"},
    {NoticeCode::Rebuilding, "rebuilding"},
    {NoticeCode::WeightsTransfer, "weights_transfer"},
    {NoticeCode::NodeLost, "node_lost"},
    {NoticeCode::SwarmRebuilt, "swarm_rebuilt"},
}};

}  // namespace detail

[[nodiscard]] constexpr std::string_view to_string(SwarmState value) {
    return detail::enum_name(value, detail::kSwarmStates);
}
[[nodiscard]] constexpr std::string_view to_string(ModelState value) {
    return detail::enum_name(value, detail::kModelStates);
}
[[nodiscard]] constexpr std::string_view to_string(DeployPhase value) {
    return detail::enum_name(value, detail::kDeployPhases);
}
[[nodiscard]] constexpr std::string_view to_string(NodeState value) {
    return detail::enum_name(value, detail::kNodeStates);
}
[[nodiscard]] constexpr std::string_view to_string(RpcState value) {
    return detail::enum_name(value, detail::kRpcStates);
}
[[nodiscard]] constexpr std::string_view to_string(Action value) { return detail::enum_name(value, detail::kActions); }
[[nodiscard]] constexpr std::string_view to_string(AgentCommand value) {
    return detail::enum_name(value, detail::kAgentCommands);
}
[[nodiscard]] constexpr std::string_view to_string(QueueReason value) {
    return detail::enum_name(value, detail::kQueueReasons);
}
[[nodiscard]] constexpr std::string_view to_string(DoneReason value) {
    return detail::enum_name(value, detail::kDoneReasons);
}
[[nodiscard]] constexpr std::string_view to_string(NoticeCode value) {
    return detail::enum_name(value, detail::kNoticeCodes);
}

[[nodiscard]] constexpr std::optional<SwarmState> parse_swarm_state(std::string_view name) {
    return detail::enum_value(name, detail::kSwarmStates);
}
[[nodiscard]] constexpr std::optional<ModelState> parse_model_state(std::string_view name) {
    return detail::enum_value(name, detail::kModelStates);
}
[[nodiscard]] constexpr std::optional<DeployPhase> parse_deploy_phase(std::string_view name) {
    return detail::enum_value(name, detail::kDeployPhases);
}
[[nodiscard]] constexpr std::optional<NodeState> parse_registry_node_state(std::string_view name) {
    return detail::enum_value(name, detail::kNodeStates);
}
[[nodiscard]] constexpr std::optional<RpcState> parse_rpc_state(std::string_view name) {
    return detail::enum_value(name, detail::kRpcStates);
}
[[nodiscard]] constexpr std::optional<Action> parse_action(std::string_view name) {
    return detail::enum_value(name, detail::kActions);
}
[[nodiscard]] constexpr std::optional<AgentCommand> parse_agent_command(std::string_view name) {
    return detail::enum_value(name, detail::kAgentCommands);
}
[[nodiscard]] constexpr std::optional<QueueReason> parse_queue_reason(std::string_view name) {
    return detail::enum_value(name, detail::kQueueReasons);
}
[[nodiscard]] constexpr std::optional<DoneReason> parse_done_reason(std::string_view name) {
    return detail::enum_value(name, detail::kDoneReasons);
}
[[nodiscard]] constexpr std::optional<NoticeCode> parse_notice_code(std::string_view name) {
    return detail::enum_value(name, detail::kNoticeCodes);
}

// Error codes shared by protocol participants.
enum class ErrorCode : std::uint8_t {
    TooLong,
    QueueFull,
    ModelNotStarted,
    PageBusy,
    InsufficientMemory,
    RecoveryFailed,
    Disbanded,
    PlacementMismatch,
    ProbeTimeout,
    EngineOom,
    EngineCrashed,
    WeightsTransferFailed,
    DeployTimeout,
    RpcVersionMismatch,
    NodeIncompatible,
    AuthFailed,
    CgroupUnavailable,
    Cancelled,
    ProtocolError,
};

namespace detail {

inline constexpr std::array<std::pair<ErrorCode, std::string_view>, 19> kErrorCodes{{
    {ErrorCode::TooLong, "too_long"},
    {ErrorCode::QueueFull, "queue_full"},
    {ErrorCode::ModelNotStarted, "model_not_started"},
    {ErrorCode::PageBusy, "page_busy"},
    {ErrorCode::InsufficientMemory, "insufficient_memory"},
    {ErrorCode::RecoveryFailed, "recovery_failed"},
    {ErrorCode::Disbanded, "disbanded"},
    {ErrorCode::PlacementMismatch, "placement_mismatch"},
    {ErrorCode::ProbeTimeout, "probe_timeout"},
    {ErrorCode::EngineOom, "engine_oom"},
    {ErrorCode::EngineCrashed, "engine_crashed"},
    {ErrorCode::WeightsTransferFailed, "weights_transfer_failed"},
    {ErrorCode::DeployTimeout, "deploy_timeout"},
    {ErrorCode::RpcVersionMismatch, "rpc_version_mismatch"},
    {ErrorCode::NodeIncompatible, "node_incompatible"},
    {ErrorCode::AuthFailed, "auth_failed"},
    {ErrorCode::CgroupUnavailable, "cgroup_unavailable"},
    {ErrorCode::Cancelled, "cancelled"},
    {ErrorCode::ProtocolError, "protocol_error"},
}};

}  // namespace detail

[[nodiscard]] constexpr std::string_view to_string(ErrorCode value) {
    return detail::enum_name(value, detail::kErrorCodes);
}

[[nodiscard]] constexpr std::optional<ErrorCode> parse_error_code(std::string_view name) {
    return detail::enum_value(name, detail::kErrorCodes);
}

}  // namespace swarm::types
