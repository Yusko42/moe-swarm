#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "dispatcher/chat_event.hpp"
#include "dispatcher/chat_request.hpp"
#include "dispatcher/engine_gateway.hpp"
#include "types/types.hpp"

namespace swarm::initiator::dispatcher::detail {

enum class RequestState : std::uint8_t {
    Queued,
    Starting,
    Active,
    Cancelling,
    Recovering,
    Completed,
    Stopped,
    Cancelled,
    Failed,
};

struct RequestRecord {
    explicit RequestRecord(ChatRequest value, std::uint64_t hash)
        : request(std::move(value)),
          payload_hash(hash),
          payload(std::make_shared<const nlohmann::json>(request.payload)) {}

    ChatRequest request;
    std::uint64_t payload_hash = 0;
    std::shared_ptr<const nlohmann::json> payload;

    RequestState state = RequestState::Queued;
    types::Attempt attempt = 1;
    types::DeploymentId deployment_id = 0;

    std::uint64_t event_id = 0;
    std::vector<ChatEvent> pending_events;
    std::size_t pending_bytes = 0;
    bool buffer_overflow = false;
    bool stream_lost = false;

    std::shared_ptr<ChatEventSink> sink;
    std::uint64_t attach_epoch = 0;
    bool stream_attached = false;
    bool stream_closed = false;

    std::unique_ptr<GenerationHandle> handle;
    std::uint64_t generation_epoch = 0;

    std::optional<std::size_t> last_position;
    std::optional<types::QueueReason> last_queue_reason;

    bool terminal = false;
    std::chrono::steady_clock::time_point terminal_at{};
    std::chrono::steady_clock::time_point cancel_deadline{};
};

}  // namespace swarm::initiator::dispatcher::detail
