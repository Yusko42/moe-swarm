#pragma once

#include <boost/asio/awaitable.hpp>
#include <boost/asio/io_context.hpp>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <vector>

#include "net/endpoint.hpp"
#include "types/types.hpp"

namespace swarm::agent {

struct Registration {
    std::string node_hw_id;
    std::string hostname;
    std::string engine_commit;
    std::string binary_sha256;
    std::uint32_t ggml_rpc_version = 0;
    types::Bytes ram_bytes = 0;  ///< Предоставленный узлу лимит --memory.
    types::Bytes mem_available_bytes = 0;
    std::uint32_t cores = 0;
    std::vector<std::string> flags;
    types::BandwidthBps mem_bw_Bps = 0;
};

struct Measurements {
    types::CpuScore cpu_score = 0;
    types::BandwidthBps bandwidth_Bps = 0;
    std::optional<unsigned int> progress_pct;
    types::Bytes available_bytes = 0;
};

struct AgentConfig {
    net::Endpoint initiator;
    net::Endpoint rpc_listen;
    std::filesystem::path rpc_executable;
    std::filesystem::path rpc_output;
    std::filesystem::path log_file;      ///< JSON-журнал агента, отдельно от вывода RPC.
    std::filesystem::path rpc_launcher;  ///< По умолчанию — swarm-agent-rpc-launcher рядом с приложением.
    std::filesystem::path cpu_backend_directory;
    std::map<std::string, std::string> cpu_backend_sha256;  ///< Имена libggml-cpu-*.so и эталонные SHA-256 сборки.
    Registration registration;
    std::optional<std::filesystem::path> cgroup_directory;
};

struct SessionIdentity {
    types::SwarmId swarm_id;
    types::NodeId node_id;
};

struct LayerMemory {
    types::Bytes weights_bytes = 0;
    types::Bytes kv_bytes = 0;
};

struct LoadingMemory {
    LayerMemory layers;
    types::Bytes base_bytes = 0;
};

struct Observed {
    std::optional<SessionIdentity> session;
    std::optional<types::MonoTimestampNs> server_ts_mono_ns;
    std::optional<LoadingMemory> loading_memory;
    types::NodeState node_state = types::NodeState::Joining;
    types::RpcState rpc_state = types::RpcState::Absent;
    types::DeploymentId deployment_id = 0;
    types::SequenceNumber seq = 0;
    types::Bytes memory_current = 0;
    types::Bytes memory_peak = 0;
    types::RttUs rtt_us = 0;
    Measurements measurements;
    std::optional<types::ErrorCode> last_error;
};

enum class ExitReason : std::uint8_t { Left, Disbanded, InitiatorLost, RegistrationFailed, Stopped };

struct AgentCallbacks {
    /** @brief Асинхронный замер из measure; отмена запрашивается при смене назначения или выходе. */
    std::function<boost::asio::awaitable<Measurements>(std::stop_token)> measure;
    std::function<void(const Observed&)> on_observed;
    /** @brief Вызывается после завершения RPC. Владелец завершает приложение. */
    std::function<void(ExitReason)> on_exit;
};

/**
 * @brief Агент одного Соседа. Все методы и callbacks выполняются в одном потоке io_context.
 * @note До создания потоков вызывающий код применяет process::ensure_memory_scope().
 * @note io_context должен работать до on_exit, чтобы дождаться остановки дочернего процесса.
 * @note Конструктор сверяет SHA-256 RPC и CPU-библиотек; создавать агент до запуска цикла событий.
 */
class Agent {
   public:
    Agent(boost::asio::io_context& context, AgentConfig config, AgentCallbacks callbacks);
    ~Agent();
    Agent(const Agent&) = delete;
    Agent& operator=(const Agent&) = delete;
    Agent(Agent&&) = delete;
    Agent& operator=(Agent&&) = delete;

    void start();
    void request_leave(bool force = false);
    void stop();
    /** @brief Обновление пассивных измерений из движка/передачи весов. */
    void update_measurements(Measurements measurements);
    /** @brief До передачи весов: объёмы из плана, базовый замер cgroup снимается здесь. */
    void begin_loading(types::DeploymentId deployment_id, LayerMemory layers);
    [[nodiscard]] Observed observed() const;

   private:
    class Session;
    std::shared_ptr<Session> session_;
};

}  // namespace swarm::agent
