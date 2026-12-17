#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include "dispatcher/chat_event.hpp"
#include "dispatcher/chat_request.hpp"
#include "dispatcher/engine_gateway.hpp"
#include "types/types.hpp"

namespace swarm::initiator::dispatcher {

enum class ModelAvailability : std::uint8_t {
    NotStarted,
    Placing,
    Ready,
    RebuildPending,
    Draining,
    Disbanding,
};

struct ModelStatus {
    ModelAvailability availability = ModelAvailability::NotStarted;
    types::DeploymentId deployment_id = 0;
    double predicted_tok_s = 0.0;
};

enum class SubmitStatus : std::uint8_t {
    Accepted,
    Duplicate,
    QueueFull,
    PageBusy,
    ModelNotStarted,
    Disbanded,
    ProtocolError,
};

struct SubmitResult {
    SubmitStatus status = SubmitStatus::Accepted;
    types::RequestId request_id{};
    std::string request_id_text;
    types::Attempt attempt = 1;
    std::string events_url;
    std::optional<std::size_t> queue_position;
};

enum class AttachStatus : std::uint8_t {
    Ok,
    UnknownRequest,
    AlreadyAttached,
    Finished,
};

enum class CancelStatus : std::uint8_t {
    UnknownRequest,
    CancelledWaiting,
    CancelledActive,
    AlreadyTerminal,
    Recovering,
};

enum class RebuildPolicy : std::uint8_t {
    DrainActive,
    RestartActive,
};

using DrainedCallback = std::function<void()>;

struct RebuildRequest {
    RebuildPolicy policy = RebuildPolicy::DrainActive;
    DrainedCallback on_drained{};
    types::NoticeCode notice = types::NoticeCode::NodeLost;
};

struct Notice {
    types::NoticeCode code = types::NoticeCode::Rebuilding;
    std::optional<int> progress_pct{};
    std::optional<std::int64_t> eta_ms{};
};

struct StopRequest {
    types::ErrorCode code = types::ErrorCode::Disbanded;
    std::string message{};
};

struct DispatcherSnapshot {
    ModelStatus model;
    std::size_t waiting = 0;
    std::uint32_t active = 0;
    std::optional<double> last_answer_tok_s;
    std::optional<types::DeploymentId> active_deployment_id;
};

class ChatDispatcher {
   public:
    using Clock = std::function<std::chrono::steady_clock::time_point()>;

    explicit ChatDispatcher(EngineGateway& engine, Clock clock = {});
    ~ChatDispatcher();

    ChatDispatcher(const ChatDispatcher&) = delete;
    ChatDispatcher& operator=(const ChatDispatcher&) = delete;
    ChatDispatcher(ChatDispatcher&&) = delete;
    ChatDispatcher& operator=(ChatDispatcher&&) = delete;

    [[nodiscard]] SubmitResult submit(ChatRequest request);
    [[nodiscard]] AttachStatus attach_status(types::RequestId id) const;
    [[nodiscard]] AttachStatus attach(types::RequestId id, std::shared_ptr<ChatEventSink> sink,
                                      std::uint64_t attach_epoch);
    [[nodiscard]] CancelStatus cancel(types::RequestId id);
    [[nodiscard]] DispatcherSnapshot snapshot() const;

    void set_model_status(ModelStatus status);
    void begin_rebuild(RebuildRequest request);
    void on_rebuild_ready(types::DeploymentId deployment_id, double predicted_tok_s);
    void on_rebuild_failed(types::ErrorCode code, const std::string& message);
    void broadcast_notice(const Notice& notice);
    void stop_all(const StopRequest& request);

    void on_engine_started(EngineStartedInfo info);
    void on_engine_token(types::RequestId id, std::string_view text, std::uint64_t generation_epoch);
    void on_engine_done(types::RequestId id, GenerationDone done);
    void on_engine_error(types::RequestId id, GenerationFailure failure);

    void on_stream_disconnected(types::RequestId id, std::uint64_t attach_epoch);
    void on_tick(std::chrono::steady_clock::time_point now);

   private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace swarm::initiator::dispatcher
