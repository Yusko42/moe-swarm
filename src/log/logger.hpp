#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "types/types.hpp"

namespace swarm::log {

/** @brief Идентификаторы роя и узла для каждой записи журнала. */
struct LogContext {
    swarm::types::SwarmId swarm_id;
    swarm::types::NodeId node_id;
};

/** @brief Имя события в snake_case и дополнительные поля журнала. */
struct LogEvent {
    std::string event;
    std::optional<swarm::types::OperationId> operation_id;
    std::optional<swarm::types::DeploymentId> deployment_id;
    std::optional<swarm::types::RequestId> request_id;
    std::optional<swarm::types::Attempt> attempt;
    std::optional<swarm::types::DeployPhase> phase;
    std::optional<swarm::types::ErrorCode> code;
    std::optional<swarm::types::Bytes> bytes;
    std::optional<swarm::types::Bytes> peak_bytes;
    std::optional<swarm::types::RttUs> rtt_us;
    std::optional<swarm::types::BandwidthBps> bandwidth_Bps;
    std::optional<std::vector<swarm::types::LayerIndex>> layers;
    std::optional<std::uint64_t> tokens;
};

/**
 * @brief Файловый JSON-журнал: запись до 4 КиБ, пять файлов по 10 МиБ.
 * @note Один экземпляр на файл. write() и flush() допускают вызовы из разных потоков.
 */
class SwarmLogger {
   public:
    SwarmLogger(const std::filesystem::path& path, const LogContext& context);
    ~SwarmLogger();

    SwarmLogger(const SwarmLogger&) = delete;
    SwarmLogger& operator=(const SwarmLogger&) = delete;
    SwarmLogger(SwarmLogger&&) = delete;
    SwarmLogger& operator=(SwarmLogger&&) = delete;

    /** @brief Добавляет время и идентификаторы; запись сохраняется до возврата из метода. */
    void write(const LogEvent& event);

    /** @brief Сбрасывает буфер файла; не гарантирует запись на физический носитель. */
    void flush();

   private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace swarm::log
