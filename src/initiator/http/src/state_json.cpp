#include "http/state_json.hpp"

#include <cstdint>
#include <nlohmann/json.hpp>
#include <utility>

namespace swarm::initiator::http {
namespace {

[[nodiscard]] nlohmann::json optional_number(const std::optional<double>& value) {
    return value.has_value() ? nlohmann::json(*value) : nlohmann::json(nullptr);
}

}  // namespace

nlohmann::json to_json(const StateSnapshot& snapshot) {
    auto progress = nlohmann::json::array();
    for (const auto& entry : snapshot.progress) {
        progress.push_back(nlohmann::json{
            {"node_id", entry.node_id},
            {"name", entry.name},
            {"progress_pct", entry.progress_pct},
            {"memory_current_bytes", entry.memory_current_bytes},
        });
    }

    auto nodes = nlohmann::json::array();
    for (const auto& node : snapshot.nodes) {
        auto layers = nlohmann::json::array();
        for (const auto layer : node.layers) {
            layers.push_back(layer);
        }
        nodes.push_back(nlohmann::json{
            {"name", node.name},
            {"role", node.role},
            {"memory_gb", node.memory_gb},
            {"layers", std::move(layers)},
            {"rtt_ms", optional_number(node.rtt_ms)},
            {"work_share_pct", optional_number(node.work_share_pct)},
            {"state", node.state},
        });
    }

    nlohmann::json result{
        {"state", snapshot.state},
        {"model_state", snapshot.model_state},
        {"flags", nlohmann::json{{"rebuild_pending", snapshot.rebuild_pending}, {"draining", snapshot.draining}}},
        {"address", snapshot.address},
        {"deploy_phase",
         snapshot.deploy_phase.has_value() ? nlohmann::json(*snapshot.deploy_phase) : nlohmann::json(nullptr)},
        {"progress", std::move(progress)},
        {"eta_ms", snapshot.eta_ms.has_value() ? nlohmann::json(*snapshot.eta_ms) : nlohmann::json(nullptr)},
        {"nodes", std::move(nodes)},
        {"speeds",
         nlohmann::json{
             {"s1_single_pc", optional_number(snapshot.speeds.s1_single_pc)},
             {"baseline_mode", snapshot.speeds.baseline_mode.has_value()
                                   ? nlohmann::json(*snapshot.speeds.baseline_mode)
                                   : nlohmann::json(nullptr)},
             {"predicted_tok_s", snapshot.speeds.predicted_tok_s},
             {"actual_tok_s", snapshot.speeds.actual_tok_s},
             {"last_answer_tok_s", optional_number(snapshot.speeds.last_answer_tok_s)},
         }},
        {"queue", nlohmann::json{{"active", snapshot.queue.active},
                                 {"waiting", static_cast<std::uint64_t>(snapshot.queue.waiting)}}},
    };
    return result;
}

}  // namespace swarm::initiator::http
