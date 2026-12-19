#pragma once

#include <chrono>
#include <optional>

#include "agent.hpp"
#include "process/process.hpp"
#include "protocol.hpp"

namespace swarm::agent::detail {

/** @brief Неблокирующая остановка: SIGTERM, через 2 секунды SIGKILL; чужой id — сразу SIGKILL. */
class RpcProcess {
   public:
    void start(const AgentConfig& config, const Desired& desired);
    void stop(bool force);
    void kill_and_wait();
    [[nodiscard]] std::optional<process::ExitStatus> poll_exit();
    [[nodiscard]] bool active() const { return child_.has_value(); }
    [[nodiscard]] bool stopping() const { return stopping_; }

   private:
    std::optional<process::ChildProcess> child_;
    bool stopping_ = false;
    std::optional<std::chrono::steady_clock::time_point> kill_at_;
};

}  // namespace swarm::agent::detail
