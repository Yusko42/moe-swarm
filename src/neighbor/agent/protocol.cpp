#include "protocol.hpp"

#include <boost/uuid/random_generator.hpp>
#include <boost/uuid/uuid_io.hpp>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>

namespace swarm::agent::detail {
namespace {
using Json = nlohmann::json;

std::uint64_t number(const Json& value) {
    if (value.is_number_unsigned()) return value.get<std::uint64_t>();
    if (value.is_number_integer()) {
        const auto n = value.get<std::int64_t>();
        if (n >= 0) return static_cast<std::uint64_t>(n);
    }
    if (value.is_string()) {
        const auto text = value.get<std::string>();
        std::uint64_t n = 0;
        const auto result = std::from_chars(text.data(), text.data() + text.size(), n);
        if (result.ec == std::errc{} && result.ptr == text.data() + text.size()) return n;
    }
    throw std::invalid_argument("protocol_error: требуется неотрицательное целое число");
}

std::uint64_t bounded(const Json& object, std::string_view key, std::uint64_t maximum) {
    const auto value = number(object.at(std::string(key)));
    if (value > maximum) throw std::invalid_argument("protocol_error: значение вне диапазона");
    return value;
}

std::string text(const Json& object, std::string_view key) {
    auto value = object.at(std::string(key)).get<std::string>();
    if (value.empty() || value.find_first_of("\r\n") != std::string::npos || value.find('\0') != std::string::npos) {
        throw std::invalid_argument("protocol_error: недопустимая строка");
    }
    return value;
}

types::Uuid uuid(std::string_view value) {
    if (value.size() != 36 || value[14] != '4' ||
        std::string_view("89abAB").find(value[19]) == std::string_view::npos) {
        throw std::invalid_argument("protocol_error: требуется UUIDv4");
    }
    types::Uuid result{};
    std::size_t offset = 0;
    for (std::size_t pos = 0; pos < value.size();) {
        if (pos == 8 || pos == 13 || pos == 18 || pos == 23) {
            if (value[pos++] != '-') throw std::invalid_argument("protocol_error: неверный UUID");
            continue;
        }
        unsigned int byte = 0;
        const auto parsed = std::from_chars(value.data() + pos, value.data() + pos + 2, byte, 16);
        if (parsed.ec != std::errc{} || parsed.ptr != value.data() + pos + 2) {
            throw std::invalid_argument("protocol_error: неверный UUID");
        }
        result.at(offset++) = static_cast<std::uint8_t>(byte);
        pos += 2;
    }
    return result;
}

Json counter(std::uint64_t value) {
    return value > types::kMaxDeploymentId ? Json(std::to_string(value)) : Json(value);
}

}  // namespace

types::DeploymentId reply_deployment_id(const Json& body) {
    return bounded(body.at("desired"), "deployment_id", types::kMaxDeploymentId);
}

Reply parse_reply(const Json& body, bool registration) {
    if (!body.is_object()) throw std::invalid_argument("protocol_error: требуется объект");
    Reply result;
    const auto& desired = body.at("desired");
    const auto action = types::parse_action(text(desired, "action"));
    if (!action) throw std::invalid_argument("protocol_error: неизвестное действие");
    result.desired.action = *action;
    result.desired.deployment_id = reply_deployment_id(body);
    const auto heartbeat = bounded(body, registration ? "heartbeat_ms" : "next_heartbeat_ms", 1100);
    if (heartbeat < 900) throw std::invalid_argument("protocol_error: пульс должен быть 1 Гц ±10%");
    result.heartbeat = std::chrono::milliseconds(heartbeat);
    // loss_timeout_ms описывает потерю Соседа на Инициаторе, а не обратный тайм-аут агента.
    if (bounded(body, "loss_timeout_ms", 15000) == 0) throw std::invalid_argument("protocol_error: нулевой тайм-аут");
    if (desired.contains("deadline_ms")) {
        const auto deadline = bounded(desired, "deadline_ms", std::numeric_limits<std::int32_t>::max());
        if (deadline == 0) throw std::invalid_argument("protocol_error: нулевой срок действия");
        result.desired.deadline = std::chrono::milliseconds(deadline);
    }
    if (*action == types::Action::RpcRunning) {
        result.desired.mem_limit_bytes = bounded(desired, "mem_limit_bytes", std::numeric_limits<std::int64_t>::max());
        result.desired.rpc_mem_mib =
            static_cast<std::uint32_t>(bounded(desired, "rpc_mem_mib", std::uint64_t{1024} * 1024));
        result.desired.threads = static_cast<std::uint32_t>(bounded(desired, "threads", 65535));
        if (result.desired.rpc_mem_mib == 0 || result.desired.threads == 0 || result.desired.mem_limit_bytes == 0) {
            throw std::invalid_argument("protocol_error: пустые параметры RPC");
        }
    }
    if (registration) {
        result.swarm_id = text(body, "swarm_id");
        result.node_id = text(body, "node_id");
        result.token = text(body, "token");
        result.session = SessionIdentity{.swarm_id = uuid(result.swarm_id), .node_id = uuid(result.node_id)};
    } else {
        const auto state = types::parse_registry_node_state(text(body, "node_state"));
        if (!state) throw std::invalid_argument("protocol_error: неизвестное состояние узла");
        result.node_state = *state;
        result.server_ts_mono_ns = bounded(body, "server_ts_mono_ns", std::numeric_limits<std::int64_t>::max());
    }
    return result;
}

Json registration_body(const AgentConfig& config) {
    const auto& r = config.registration;
    // Built once per Agent::Session. A retried POST reuses the same body.
    return {
        {"protocol_version", types::kProtocolVersion},
        {"node_hw_id", r.node_hw_id},
        {"agent_instance_id", boost::uuids::to_string(boost::uuids::random_generator{}())},
        {"hostname", r.hostname},
        {"engine",
         {{"commit", r.engine_commit}, {"binary_sha256", r.binary_sha256}, {"ggml_rpc_version", r.ggml_rpc_version}}},
        {"caps",
         {{"ram_bytes", counter(r.ram_bytes)},
          {"mem_available_bytes", counter(r.mem_available_bytes)},
          {"cores", r.cores},
          {"flags", r.flags},
          {"mem_bw_Bps", counter(r.mem_bw_Bps)}}},
        {"listen", {{"iface", config.rpc_listen.host}, {"rpc_port", config.rpc_listen.port}}}};
}

Json heartbeat_body(const Observed& observed, const AgentConfig& config, const std::string& swarm_id,
                    const std::string& node_id) {
    const auto timestamp =
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
            .count();
    Json rpc{{"state", types::to_string(observed.rpc_state)},
             {"deployment_id", observed.deployment_id},
             {"port", config.rpc_listen.port},
             {"memory_current_bytes", counter(observed.memory_current)}};
    if (observed.measurements.progress_pct) rpc["progress_pct"] = *observed.measurements.progress_pct;
    Json body{{"swarm_id", swarm_id},
              {"node_id", node_id},
              {"seq", observed.seq},
              {"ts_mono_ns", counter(static_cast<std::uint64_t>(timestamp))},
              {"rpc", std::move(rpc)},
              {"memory",
               {{"used_bytes", counter(observed.memory_current)},
                {"limit_bytes", counter(config.registration.ram_bytes)},
                {"peak_bytes", counter(observed.memory_peak)}}},
              {"measurements",
               {{"rtt_us", observed.rtt_us},
                {"bandwidth_Bps", counter(observed.measurements.bandwidth_Bps)},
                {"cpu_score", observed.measurements.cpu_score}}},
              {"last_error", observed.last_error ? Json(types::to_string(*observed.last_error)) : Json(nullptr)}};
    if (observed.measurements.available_bytes) {
        body["measurements"]["mem_bw_Bps"] = counter(observed.measurements.mem_bw_Bps);
        body["memory"]["available_bytes"] = counter(observed.measurements.available_bytes);
    }
    return body;
}

}  // namespace swarm::agent::detail
