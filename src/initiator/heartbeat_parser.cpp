#include "heartbeat_parser.hpp"

#include <charconv>
#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>

#include "types/types.hpp"

namespace swarm::initiator {
namespace {

using nlohmann::json;

[[nodiscard]] tl::unexpected<HeartbeatParseError> fail(std::string code) {
    return tl::unexpected(HeartbeatParseError{.code = std::move(code)});
}

[[nodiscard]] tl::expected<types::RpcState, HeartbeatParseError> parse_rpc_state(const json& rpc) {
    const auto it = rpc.find("state");
    if (it == rpc.end()) {
        return fail("invalid_rpc_state");
    }
    if (!it->is_string()) {
        return fail("invalid_rpc_state");
    }
    const auto parsed = types::parse_rpc_state(it->get<std::string>());
    if (!parsed) {
        return fail("invalid_rpc_state");
    }
    return *parsed;
}

[[nodiscard]] tl::expected<std::uint64_t, HeartbeatParseError> parse_deployment_id(const json& rpc) {
    const auto it = rpc.find("deployment_id");
    if (it == rpc.end()) {
        return fail("invalid_deployment_id");
    }
    std::uint64_t id = 0;
    if (it->is_number_unsigned()) {
        id = it->get<std::uint64_t>();
    } else if (it->is_string()) {
        const auto text = it->get<std::string>();
        const auto* first = text.data();
        const auto* last = first + text.size();
        const auto result = std::from_chars(first, last, id);
        if (result.ec != std::errc{} || result.ptr != last) {
            return fail("invalid_deployment_id");
        }
    } else {
        return fail("invalid_deployment_id");
    }
    if (id > types::kMaxDeploymentId) {
        return fail("invalid_deployment_id");
    }
    return id;
}

[[nodiscard]] tl::expected<std::uint16_t, HeartbeatParseError> parse_rpc_port(const json& rpc) {
    const auto it = rpc.find("port");
    if (it == rpc.end()) {
        return fail("invalid_port");
    }
    if (!it->is_number_integer()) {
        return fail("invalid_port");
    }
    const auto raw = it->get<std::int64_t>();
    if (raw < 0 || raw > std::numeric_limits<std::uint16_t>::max()) {
        return fail("invalid_port");
    }
    return static_cast<std::uint16_t>(raw);
}

[[nodiscard]] tl::expected<void, HeartbeatParseError> apply_measurements(const json& body, Measurements& out) {
    const auto it = body.find("measurements");
    if (it == body.end()) {
        return {};
    }
    if (!it->is_object()) {
        return fail("invalid_measurements");
    }
    const auto& m = *it;
    if (const auto rtt = m.find("rtt_us"); rtt != m.end()) {
        if (!rtt->is_number_unsigned()) {
            return fail("invalid_rtt_us");
        }
        const auto value = rtt->get<std::uint64_t>();
        if (value > INT32_MAX) {
            return fail("invalid_rtt_us");
        }
        out.rtt_us = static_cast<std::uint32_t>(value);
    }
    if (const auto bandwidth = m.find("bandwidth_Bps"); bandwidth != m.end()) {
        if (!bandwidth->is_number_unsigned()) {
            return fail("invalid_bandwidth_Bps");
        }
        out.bandwidth_bps = bandwidth->get<std::uint64_t>();
        if (out.bandwidth_bps > INT64_MAX) return fail("invalid_bandwidth_Bps");
    }
    if (const auto bw = m.find("mem_bw_Bps"); bw != m.end()) {
        if (!bw->is_number_unsigned() || !bw->get<std::uint64_t>() || bw->get<std::uint64_t>() > INT64_MAX) {
            return fail("invalid_mem_bw_Bps");
        }
        out.mem_bw_Bps = bw->get<std::uint64_t>();
    }
    if (const auto cpu = m.find("cpu_score"); cpu != m.end()) {
        if (!cpu->is_number()) {
            return fail("invalid_cpu_score");
        }
        out.cpu_score = cpu->get<double>();
        if (!std::isfinite(out.cpu_score) || out.cpu_score < 0) return fail("invalid_cpu_score");
    }
    return {};
}

}  // namespace

tl::expected<ObservedState, HeartbeatParseError> parse_heartbeat(const nlohmann::json& body,
                                                                 const ObservedState& previous) {
    if (!body.is_object()) {
        return fail("bad_json");
    }

    ObservedState observed = previous;

    if (const auto seq_it = body.find("seq"); seq_it != body.end()) {
        if (!seq_it->is_number_unsigned()) {
            return fail("invalid_seq");
        }
        observed.seq = seq_it->get<std::uint64_t>();
    }

    if (const auto rpc_it = body.find("rpc"); rpc_it != body.end()) {
        if (!rpc_it->is_object()) {
            return fail("invalid_rpc");
        }
        const auto& rpc = *rpc_it;
        if (rpc.contains("state")) {
            const auto state = parse_rpc_state(rpc);
            if (!state) {
                return fail(state.error().code);
            }
            observed.rpc_state = *state;
        }
        if (rpc.contains("deployment_id")) {
            const auto id = parse_deployment_id(rpc);
            if (!id) {
                return fail(id.error().code);
            }
            if (observed.deployment_id != *id) observed.measurements = {};
            observed.deployment_id = *id;
        }
        if (rpc.contains("port")) {
            const auto port = parse_rpc_port(rpc);
            if (!port) {
                return fail(port.error().code);
            }
            observed.rpc_port = *port;
        }
    }

    if (const auto m = apply_measurements(body, observed.measurements); !m) {
        return fail(m.error().code);
    }

    if (const auto memory_it = body.find("memory"); memory_it != body.end()) {
        if (!memory_it->is_object()) {
            return fail("invalid_memory");
        }
        const auto& memory = *memory_it;
        const bool has_memory_observation = memory.contains("available_bytes") || memory.contains("used_bytes") ||
                                            memory.contains("limit_bytes") || memory.contains("peak_bytes");
        if (has_memory_observation) {
            if (!body.contains("rpc") || !body.at("rpc").is_object() || !body.at("rpc").contains("deployment_id")) {
                return fail("missing_memory_deployment_id");
            }
            if (observed.memory_deployment_id != observed.deployment_id) {
                observed.memory_current_bytes.reset();
                observed.memory_limit_bytes.reset();
                observed.memory_peak_bytes.reset();
            }
            observed.memory_deployment_id = observed.deployment_id;
        }
        const auto apply_memory_value =
            [&memory](std::string_view key,
                      std::optional<std::uint64_t>& target) -> tl::expected<void, HeartbeatParseError> {
            const auto value_it = memory.find(key);
            if (value_it == memory.end()) {
                return {};
            }
            if (!value_it->is_number_unsigned()) {
                return fail("invalid_memory_" + std::string{key});
            }
            target = value_it->get<std::uint64_t>();
            return {};
        };
        if (const auto available = memory.find("available_bytes"); available != memory.end()) {
            if (!available->is_number_unsigned() || !available->get<std::uint64_t>() ||
                available->get<std::uint64_t>() > INT64_MAX)
                return fail("invalid_memory_available_bytes");
            observed.measurements.available_bytes = available->get<std::uint64_t>();
        }
        if (const auto result = apply_memory_value("used_bytes", observed.memory_current_bytes); !result) {
            return fail(result.error().code);
        }
        if (const auto result = apply_memory_value("limit_bytes", observed.memory_limit_bytes); !result) {
            return fail(result.error().code);
        }
        if (const auto result = apply_memory_value("peak_bytes", observed.memory_peak_bytes); !result) {
            return fail(result.error().code);
        }
    }

    return observed;
}

}  // namespace swarm::initiator
