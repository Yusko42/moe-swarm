#pragma once  // NOLINT(llvm-header-guard)

#include <cstdint>
#include <string_view>

#include "types/types.hpp"

namespace swarm::initiator::engine {

// Internal error Engine adapter
enum class EngineError : std::uint8_t {
    // Lifecycle
    AlreadyRunning,   // start() при активном процессе; §5.1: старый и новый экземпляры не сосуществуют
    SpawnFailed,      // fork/exec не удался
    PortBusy,         // порт занят (bind провалился)
    ReadyTimeout,     // /health не стал 200 за отведённый срок (§5.1: verify timeout)

    // HTTP to llama-server
    ConnectionFailed,   // connect/read timeout, refusal, reset
    MalformedResponse,  // JSON/SSE не разобрался
    HttpClientError,    // 4xx от llama-server (кроме exceed_context_size_error)
    HttpServerError,    // 5xx от llama-server

    // Context
    ContextExceeded,  // 400 exceed_context_size_error -> TooLong

    // Process
    ProcessKilled,   // SIGKILL from wrong stop() -> victim cgroup-oomkill (oom_score_adj=500)
    ProcessCrashed,  // another signal or non-zero exit

    // Cancel
    Cancelled,  // cancalled by GenerationHandle::cancel()
};

// For logs
[[nodiscard]] constexpr std::string_view to_string(EngineError error) {
    switch (error) {
        case EngineError::AlreadyRunning:
            return "already_running";
        case EngineError::SpawnFailed:
            return "spawn_failed";
        case EngineError::PortBusy:
            return "port_busy";
        case EngineError::ReadyTimeout:
            return "ready_timeout";
        case EngineError::ConnectionFailed:
            return "connection_failed";
        case EngineError::MalformedResponse:
            return "malformed_response";
        case EngineError::HttpClientError:
            return "http_client_error";
        case EngineError::HttpServerError:
            return "http_server_error";
        case EngineError::ContextExceeded:
            return "context_exceeded";
        case EngineError::ProcessKilled:
            return "process_killed";
        case EngineError::ProcessCrashed:
            return "process_crashed";
        case EngineError::Cancelled:
            return "cancelled";
    }
    return {};  // unreachable; unknown numeric value
}

// Mapping to types::ErrorCode for callbacks EngineGateway.
// GenerationFailure::code, EstimateCallback(code).
//
// Key cases:
//   ProcessKilled   -> EngineOom      (SIGKILL with expected_stop_ = false)
//   ReadyTimeout    -> DeployTimeout
//   ContextExceeded -> TooLong
//   Cancelled       -> Cancelled
[[nodiscard]] constexpr types::ErrorCode to_error_code(EngineError error) noexcept {
    switch (error) {
        case EngineError::AlreadyRunning:
        case EngineError::MalformedResponse:
        case EngineError::HttpClientError:
            return types::ErrorCode::ProtocolError;

        case EngineError::SpawnFailed:
        case EngineError::PortBusy:
        case EngineError::ConnectionFailed:
        case EngineError::HttpServerError:
        case EngineError::ProcessCrashed:
            return types::ErrorCode::EngineCrashed;

        case EngineError::ReadyTimeout:
            return types::ErrorCode::DeployTimeout;

        case EngineError::ContextExceeded:
            return types::ErrorCode::TooLong;

        case EngineError::ProcessKilled:
            return types::ErrorCode::EngineOom;

        case EngineError::Cancelled:
            return types::ErrorCode::Cancelled;
    }
    return types::ErrorCode::EngineCrashed;  // unreachable; silences -Wreturn-type
}

}  // namespace swarm::initiator::engine