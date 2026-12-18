#include "http/agent_protocol.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include "http/chat_protocol.hpp"
#include "net/endpoint.hpp"
#include "registry/states.hpp"
#include "types/types.hpp"

namespace swarm::initiator::http {
namespace {

using nlohmann::json;

[[nodiscard]] tl::unexpected<AgentParseError> fail(AgentErrorKind kind, std::string detail = {}) {
    return tl::unexpected(AgentParseError{.kind = kind, .detail = std::move(detail)});
}

[[nodiscard]] std::string_view trim(std::string_view text) {
    while (!text.empty() &&
           (text.front() == ' ' || text.front() == '\t' || text.front() == '\r' || text.front() == '\n')) {
        text.remove_prefix(1);
    }
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\r' || text.back() == '\n')) {
        text.remove_suffix(1);
    }
    return text;
}

[[nodiscard]] tl::expected<json, AgentParseError> parse_object(std::string_view body) {
    auto value = json::parse(body.begin(), body.end(), nullptr, false);
    if (value.is_discarded() || !value.is_object()) {
        return fail(AgentErrorKind::Protocol, "invalid_json");
    }
    return value;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
[[nodiscard]] std::optional<AgentParseError> check_transport(std::string_view protocol_version,
                                                             std::string_view content_type) {
    if (!is_json_content_type(content_type)) {
        return AgentParseError{.kind = AgentErrorKind::UnsupportedMediaType, .detail = "unsupported_media_type"};
    }
    if (trim(protocol_version) != "1") {
        return AgentParseError{.kind = AgentErrorKind::Incompatible, .detail = "unsupported_protocol_version"};
    }
    return std::nullopt;
}

[[nodiscard]] bool get_string(const json& object, std::string_view key, std::string& out, bool allow_empty = false) {
    const auto it = object.find(key);
    if (it == object.end() || !it->is_string()) {
        return false;
    }
    auto value = it->get<std::string>();
    if (!allow_empty && value.empty()) {
        return false;
    }
    out = std::move(value);
    return true;
}

[[nodiscard]] bool get_uint(const json& value, std::uint64_t& out) {
    if (value.is_number_unsigned()) {
        out = value.get<std::uint64_t>();
        return true;
    }
    if (value.is_number_integer()) {
        const auto signed_value = value.get<std::int64_t>();
        if (signed_value < 0) {
            return false;
        }
        out = static_cast<std::uint64_t>(signed_value);
        return true;
    }
    return false;
}

[[nodiscard]] bool get_uint_field(const json& object, std::string_view key, std::uint64_t& out) {
    const auto it = object.find(key);
    if (it == object.end()) {
        return false;
    }
    return get_uint(*it, out);
}

[[nodiscard]] bool get_optional_uint_field(const json& object, std::string_view key,
                                           std::optional<std::uint64_t>& out) {
    const auto it = object.find(key);
    if (it == object.end()) {
        return true;
    }
    std::uint64_t value = 0;
    if (!get_uint(*it, value)) {
        return false;
    }
    out = value;
    return true;
}

[[nodiscard]] bool get_optional_uint32_field(const json& object, std::string_view key,
                                             std::optional<std::uint32_t>& out) {
    std::optional<std::uint64_t> value;
    if (!get_optional_uint_field(object, key, value)) {
        return false;
    }
    if (value.has_value()) {
        if (*value > std::numeric_limits<std::uint32_t>::max()) {
            return false;
        }
        out = static_cast<std::uint32_t>(*value);
    }
    return true;
}

[[nodiscard]] bool get_optional_port_field(const json& object, std::string_view key,
                                           std::optional<std::uint16_t>& out) {
    std::optional<std::uint64_t> value;
    if (!get_optional_uint_field(object, key, value)) {
        return false;
    }
    if (value.has_value()) {
        if (*value > std::numeric_limits<std::uint16_t>::max()) {
            return false;
        }
        out = static_cast<std::uint16_t>(*value);
    }
    return true;
}

[[nodiscard]] bool get_deployment_id(const json& value, types::DeploymentId& out) {
    std::uint64_t parsed = 0;
    if (value.is_string()) {
        const auto text = value.get<std::string>();
        const auto* first = text.data();
        const auto* last = first + text.size();
        const auto result = std::from_chars(first, last, parsed);
        if (result.ec != std::errc{} || result.ptr != last) {
            return false;
        }
    } else if (!get_uint(value, parsed)) {
        return false;
    }
    if (parsed > types::kMaxDeploymentId) {
        return false;
    }
    out = parsed;
    return true;
}

[[nodiscard]] bool is_hex64(std::string_view text) {
    if (text.size() != 64) {
        return false;
    }
    for (const char ch : text) {
        const bool digit = ch >= '0' && ch <= '9';
        const bool lower = ch >= 'a' && ch <= 'f';
        const bool upper = ch >= 'A' && ch <= 'F';
        if (!digit && !lower && !upper) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool is_ipv4(std::string_view text) {
    if (text.empty() || text.size() > 15) {
        return false;
    }
    const auto endpoint = net::parse_endpoint(std::string{text} + ":1");
    return endpoint.has_value() && endpoint->host == text;
}

[[nodiscard]] bool parse_join_body(const json& body, JoinRequest& out) {
    if (!get_string(body, "node_hw_id", out.node_hw_id) || !is_hex64(out.node_hw_id)) {
        return false;
    }
    if (!get_string(body, "hostname", out.hostname)) {
        return false;
    }

    const auto engine_it = body.find("engine");
    if (engine_it == body.end() || !engine_it->is_object()) {
        return false;
    }
    if (!get_string(*engine_it, "commit", out.engine.commit) ||
        !get_string(*engine_it, "binary_sha256", out.engine.binary_sha256)) {
        return false;
    }
    std::uint64_t rpc_version = 0;
    if (!get_uint_field(*engine_it, "ggml_rpc_version", rpc_version) ||
        rpc_version > std::numeric_limits<std::uint32_t>::max()) {
        return false;
    }
    out.engine.ggml_rpc_version = static_cast<std::uint32_t>(rpc_version);

    const auto caps_it = body.find("caps");
    if (caps_it == body.end() || !caps_it->is_object()) {
        return false;
    }
    const auto& caps = *caps_it;
    std::uint64_t cores = 0;
    if (!get_uint_field(caps, "ram_bytes", out.ram_bytes) || out.ram_bytes == 0 ||
        !get_uint_field(caps, "mem_available_bytes", out.mem_available_bytes) || out.mem_available_bytes == 0 ||
        !get_uint_field(caps, "cores", cores) || cores == 0 || cores > std::numeric_limits<std::uint32_t>::max() ||
        !get_uint_field(caps, "mem_bw_Bps", out.mem_bw_Bps) || out.mem_bw_Bps == 0) {
        return false;
    }
    out.cores = static_cast<std::uint32_t>(cores);
    const auto flags_it = caps.find("flags");
    if (flags_it == caps.end() || !flags_it->is_array()) {
        return false;
    }
    out.flags.clear();
    for (const auto& flag : *flags_it) {
        if (!flag.is_string()) {
            return false;
        }
        out.flags.push_back(flag.get<std::string>());
    }

    const auto listen_it = body.find("listen");
    if (listen_it == body.end() || !listen_it->is_object()) {
        return false;
    }
    std::uint64_t rpc_port = 0;
    if (!get_string(*listen_it, "iface", out.listen_iface) || !is_ipv4(out.listen_iface) ||
        !get_uint_field(*listen_it, "rpc_port", rpc_port) || rpc_port == 0 ||
        rpc_port > std::numeric_limits<std::uint16_t>::max()) {
        return false;
    }
    out.rpc_port = static_cast<std::uint16_t>(rpc_port);
    return true;
}

[[nodiscard]] bool parse_heartbeat_rpc(const json& body, HeartbeatRequest& out) {
    const auto rpc_it = body.find("rpc");
    if (rpc_it == body.end()) {
        return true;
    }
    if (!rpc_it->is_object()) {
        return false;
    }
    const auto& rpc = *rpc_it;
    if (const auto state_it = rpc.find("state"); state_it != rpc.end()) {
        if (!state_it->is_string()) {
            return false;
        }
        const auto state = types::parse_rpc_state(state_it->get<std::string>());
        if (!state.has_value()) {
            return false;
        }
        out.rpc_state = *state;
    }
    if (const auto id_it = rpc.find("deployment_id"); id_it != rpc.end()) {
        types::DeploymentId id = 0;
        if (!get_deployment_id(*id_it, id)) {
            return false;
        }
        out.deployment_id = id;
    }
    if (!get_optional_port_field(rpc, "port", out.rpc_port)) {
        return false;
    }
    if (const auto progress_it = rpc.find("progress_pct"); progress_it != rpc.end()) {
        std::uint64_t progress = 0;
        if (!get_uint(*progress_it, progress) || progress > 100) {
            return false;
        }
        out.progress_pct = static_cast<int>(progress);
    }
    if (!get_optional_uint_field(rpc, "memory_current_bytes", out.rpc_memory_current_bytes)) {
        return false;
    }
    return true;
}

[[nodiscard]] bool parse_heartbeat_memory(const json& body, HeartbeatRequest& out) {
    const auto memory_it = body.find("memory");
    if (memory_it == body.end()) {
        return true;
    }
    if (!memory_it->is_object()) {
        return false;
    }
    const auto& memory = *memory_it;
    return get_optional_uint_field(memory, "used_bytes", out.memory_used_bytes) &&
           get_optional_uint_field(memory, "limit_bytes", out.memory_limit_bytes) &&
           get_optional_uint_field(memory, "peak_bytes", out.memory_peak_bytes);
}

[[nodiscard]] bool parse_heartbeat_measurements(const json& body, HeartbeatRequest& out) {
    const auto measurements_it = body.find("measurements");
    if (measurements_it == body.end()) {
        return true;
    }
    if (!measurements_it->is_object()) {
        return false;
    }
    const auto& measurements = *measurements_it;
    if (!get_optional_uint32_field(measurements, "rtt_us", out.rtt_us)) {
        return false;
    }
    if (!get_optional_uint_field(measurements, "bandwidth_Bps", out.bandwidth_bps)) {
        return false;
    }
    if (const auto cpu_it = measurements.find("cpu_score"); cpu_it != measurements.end()) {
        if (!cpu_it->is_number()) {
            return false;
        }
        const auto value = cpu_it->get<double>();
        if (!std::isfinite(value) || value < 0.0) {
            return false;
        }
        out.cpu_score = value;
    }
    return true;
}

[[nodiscard]] bool parse_heartbeat_body(const json& body, HeartbeatRequest& out) {
    if (!get_string(body, "swarm_id", out.swarm_id) || !get_string(body, "node_id", out.node_id) ||
        !get_uint_field(body, "seq", out.seq) || !get_uint_field(body, "ts_mono_ns", out.ts_mono_ns)) {
        return false;
    }
    if (!parse_heartbeat_rpc(body, out) || !parse_heartbeat_memory(body, out) ||
        !parse_heartbeat_measurements(body, out)) {
        return false;
    }
    if ((out.progress_pct.has_value() || out.rpc_memory_current_bytes.has_value() ||
         out.memory_used_bytes.has_value() || out.memory_limit_bytes.has_value() ||
         out.memory_peak_bytes.has_value()) &&
        !out.deployment_id.has_value()) {
        return false;
    }
    if (const auto error_it = body.find("last_error"); error_it != body.end()) {
        out.last_error_present = true;

        if (error_it->is_null()) {
            out.last_error.reset();
        } else if (error_it->is_string()) {
            out.last_error = error_it->get<std::string>();
        } else {
            return false;
        }
    }
    if (const auto results_it = body.find("command_results"); results_it != body.end()) {
        if (!results_it->is_array()) {
            return false;
        }
        for (const auto& item : *results_it) {
            if (!item.is_object()) {
                return false;
            }
            std::uint64_t command_id = 0;
            std::string status_text;
            if (!get_uint_field(item, "command_id", command_id) || command_id == 0 ||
                !get_string(item, "status", status_text)) {
                return false;
            }
            const auto status = parse_command_result_status(status_text);
            if (!status.has_value()) {
                return false;
            }
            const auto duplicate =
                std::find_if(out.command_results.begin(), out.command_results.end(),
                             [command_id](const CommandResult& result) { return result.command_id == command_id; });
            if (duplicate != out.command_results.end()) {
                return false;
            }
            CommandResult result{.command_id = command_id, .status = *status, .error = std::nullopt};
            if (const auto result_error = item.find("error"); result_error != item.end()) {
                if (result_error->is_string()) {
                    result.error = result_error->get<std::string>();
                } else if (!result_error->is_null()) {
                    return false;
                }
            }
            out.command_results.push_back(std::move(result));
        }
    }
    return true;
}

}  // namespace

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
tl::expected<JoinRequest, AgentParseError> parse_join_request(std::string_view body, std::string_view protocol_version,
                                                              std::string_view content_type) {
    if (const auto error = check_transport(protocol_version, content_type); error.has_value()) {
        return fail(error->kind, error->detail);
    }
    auto parsed = parse_object(body);
    if (!parsed.has_value()) {
        return fail(parsed.error().kind, parsed.error().detail);
    }
    const auto version_it = parsed->find("protocol_version");
    std::uint64_t version = 0;
    if (version_it == parsed->end() || !get_uint(*version_it, version)) {
        return fail(AgentErrorKind::Protocol, "invalid_protocol_version");
    }
    if (version != types::kProtocolVersion) {
        return fail(AgentErrorKind::Incompatible, "unsupported_protocol_version");
    }
    JoinRequest request;
    if (!parse_join_body(*parsed, request)) {
        return fail(AgentErrorKind::Protocol, "invalid_join_request");
    }
    return request;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
tl::expected<HeartbeatRequest, AgentParseError> parse_heartbeat_request(std::string_view body,
                                                                        std::string_view protocol_version,
                                                                        std::string_view content_type) {
    if (const auto error = check_transport(protocol_version, content_type); error.has_value()) {
        return fail(error->kind, error->detail);
    }
    auto parsed = parse_object(body);
    if (!parsed.has_value()) {
        return fail(parsed.error().kind, parsed.error().detail);
    }
    HeartbeatRequest request;
    if (!parse_heartbeat_body(*parsed, request)) {
        return fail(AgentErrorKind::Protocol, "invalid_heartbeat_request");
    }
    return request;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
tl::expected<LeaveRequest, AgentParseError> parse_leave_request(std::string_view body,
                                                                std::string_view protocol_version,
                                                                std::string_view content_type) {
    if (const auto error = check_transport(protocol_version, content_type); error.has_value()) {
        return fail(error->kind, error->detail);
    }
    auto parsed = parse_object(body);
    if (!parsed.has_value()) {
        return fail(parsed.error().kind, parsed.error().detail);
    }
    LeaveRequest request;
    if (!get_string(*parsed, "swarm_id", request.swarm_id) || !get_string(*parsed, "node_id", request.node_id)) {
        return fail(AgentErrorKind::Protocol, "invalid_leave_request");
    }
    return request;
}

nlohmann::json to_json(const DesiredAction& desired) {
    nlohmann::json result{
        {"action", desired.action}, {"deployment_id", desired.deployment_id}, {"command_id", desired.command_id}};
    if (desired.mem_limit_bytes.has_value()) {
        result["mem_limit_bytes"] = *desired.mem_limit_bytes;
    }
    if (desired.rpc_mem_mib.has_value()) {
        result["rpc_mem_mib"] = *desired.rpc_mem_mib;
    }
    if (desired.threads.has_value()) {
        result["threads"] = *desired.threads;
    }
    if (desired.deadline_ms.has_value()) {
        result["deadline_ms"] = *desired.deadline_ms;
    }
    return result;
}

nlohmann::json to_json(const JoinReply& reply) {
    return nlohmann::json{
        {"swarm_id", reply.swarm_id},
        {"node_id", reply.node_id},
        {"token", reply.token},
        {"heartbeat_ms", reply.heartbeat_ms},
        {"loss_timeout_ms", reply.loss_timeout_ms},
        {"desired", to_json(reply.desired)},
    };
}

nlohmann::json to_json(const HeartbeatReply& reply) {
    return nlohmann::json{
        {"server_ts_mono_ns", reply.server_ts_mono_ns},
        {"node_state", reply.node_state},
        {"desired", to_json(reply.desired)},
        {"confirmed_command_ids", reply.confirmed_command_ids},
        {"next_heartbeat_ms", reply.next_heartbeat_ms},
        {"loss_timeout_ms", reply.loss_timeout_ms},
    };
}

nlohmann::json to_json(const LeaveReply& reply) { return nlohmann::json{{"requested", reply.requested}}; }

}  // namespace swarm::initiator::http
