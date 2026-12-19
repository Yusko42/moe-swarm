#include "engine/placement_diagnostics.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <limits>
#include <utility>

namespace swarm::initiator::engine {
namespace {

constexpr std::string_view kUsingDevice = "using device ";
constexpr std::string_view kLoadTensorsLayer = "load_tensors: layer";
constexpr std::string_view kAssignedToDevice = " assigned to device ";

[[nodiscard]] bool is_space(char value) noexcept {
    return value == ' ' || value == '\t' || value == '\r' || value == '\n' || value == '\f' || value == '\v';
}

[[nodiscard]] std::string_view trim(std::string_view value) noexcept {
    while (!value.empty() && is_space(value.front())) {
        value.remove_prefix(1);
    }
    while (!value.empty() && is_space(value.back())) {
        value.remove_suffix(1);
    }
    return value;
}

[[nodiscard]] bool parse_layer_index(std::string_view value, std::uint16_t& out) noexcept {
    value = trim(value);
    if (value.empty()) {
        return false;
    }
    std::uint32_t parsed = 0;
    const auto* begin = value.data();
    const auto* end = value.data() + value.size();
    const auto [next, error] = std::from_chars(begin, end, parsed);
    if (error != std::errc{} || next != end || parsed > std::numeric_limits<std::uint16_t>::max()) {
        return false;
    }
    out = static_cast<std::uint16_t>(parsed);
    return true;
}

}  // namespace

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): mirrors the public parser config fields.
PlacementLogParser::PlacementLogParser(std::uint16_t expected_layers, types::DeploymentId deployment_id,
                                       std::size_t max_line_length)
    : expected_layers_(expected_layers),
      deployment_id_(deployment_id),
      max_line_length_(max_line_length == 0 ? 1U : max_line_length) {}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): mirrors the public parser config fields.
void PlacementLogParser::reset(std::uint16_t expected_layers, types::DeploymentId deployment_id) {
    deployment_id_ = deployment_id;
    line_.clear();
    discarding_line_ = false;
    parse_error_ = false;
    layer_to_device_.clear();
    output_layer_device_.reset();
    device_endpoints_.clear();
    set_expected_layers(expected_layers);
}

void PlacementLogParser::set_expected_layers(std::uint16_t expected_layers) {
    expected_layers_ = expected_layers;
    for (const auto& [layer, device] : layer_to_device_) {
        (void)device;
        if (layer >= expected_layers_) {
            parse_error_ = true;
            break;
        }
    }
}

void PlacementLogParser::feed(std::string_view bytes) {
    for (const char value : bytes) {
        if (value == '\n') {
            if (!discarding_line_) {
                if (!line_.empty() && line_.back() == '\r') {
                    line_.pop_back();
                }
                if (!line_.empty()) {
                    process_line(line_);
                }
            }
            line_.clear();
            discarding_line_ = false;
            continue;
        }
        if (discarding_line_) {
            continue;
        }
        if (line_.size() >= max_line_length_) {
            line_.clear();
            discarding_line_ = true;
            continue;
        }
        line_.push_back(value);
    }
}

void PlacementLogParser::finish() {
    if (!discarding_line_ && !line_.empty()) {
        if (line_.back() == '\r') {
            line_.pop_back();
        }
        if (!line_.empty()) {
            process_line(line_);
        }
    }
    line_.clear();
    discarding_line_ = false;
}

bool PlacementLogParser::complete() const noexcept {
    if (parse_error_ || expected_layers_ == 0 || layer_to_device_.size() != expected_layers_) {
        return false;
    }
    for (std::uint32_t layer = 0; layer < expected_layers_; ++layer) {
        if (!layer_to_device_.contains(static_cast<std::uint16_t>(layer))) {
            return false;
        }
    }
    return true;
}

std::optional<std::string> PlacementLogParser::endpoint_for_device(std::string_view device) const {
    const auto it = device_endpoints_.find(std::string{device});
    if (it == device_endpoints_.end()) {
        return std::nullopt;
    }
    return it->second;
}

void PlacementLogParser::process_line(std::string_view line) {
    if (const auto position = line.find(kUsingDevice); position != std::string_view::npos) {
        handle_using_device(line, position + kUsingDevice.size());
        return;
    }
    if (const auto position = line.find(kLoadTensorsLayer); position != std::string_view::npos) {
        handle_layer_assignment(line, position + kLoadTensorsLayer.size());
    }
}

void PlacementLogParser::handle_using_device(std::string_view line, std::size_t position) {
    if (position >= line.size()) {
        return;
    }
    auto rest = line.substr(position);
    while (!rest.empty() && is_space(rest.front())) {
        rest.remove_prefix(1);
    }
    if (rest.empty()) {
        return;
    }

    const auto name_end = rest.find_first_of(" \t\r\n(");
    const auto name = trim(rest.substr(0, name_end));
    if (name.empty()) {
        return;
    }
    rest = name_end == std::string_view::npos ? std::string_view{} : rest.substr(name_end);
    while (!rest.empty() && is_space(rest.front())) {
        rest.remove_prefix(1);
    }

    std::string description;
    if (!rest.empty() && rest.front() == '(') {
        const auto close = rest.find(')');
        if (close != std::string_view::npos) {
            description = std::string{trim(rest.substr(1, close - 1))};
        }
    }

    const std::string device{name};
    if (const auto existing = device_endpoints_.find(device); existing != device_endpoints_.end()) {
        if (existing->second != description) {
            parse_error_ = true;
        }
        return;
    }
    device_endpoints_.emplace(device, std::move(description));
}

void PlacementLogParser::handle_layer_assignment(std::string_view line, std::size_t position) {
    if (position >= line.size()) {
        return;
    }
    if (!is_space(line[position]) && !std::isdigit(static_cast<unsigned char>(line[position]))) {
        // e.g. "load_tensors: layers ..." aggregating/unknown debug line.
        return;
    }
    auto rest = line.substr(position);
    while (!rest.empty() && is_space(rest.front())) {
        rest.remove_prefix(1);
    }
    if (rest.empty()) {
        parse_error_ = true;
        return;
    }

    std::size_t number_end = 0;
    while (number_end < rest.size() && std::isdigit(static_cast<unsigned char>(rest[number_end]))) {
        ++number_end;
    }
    std::uint16_t layer = 0;
    if (number_end == 0 || !parse_layer_index(rest.substr(0, number_end), layer)) {
        parse_error_ = true;
        return;
    }
    rest = rest.substr(number_end);

    const auto marker = rest.find(kAssignedToDevice);
    if (marker == std::string_view::npos) {
        parse_error_ = true;
        return;
    }
    rest = rest.substr(marker + kAssignedToDevice.size());
    const auto comma = rest.find(',');
    auto device = trim(comma == std::string_view::npos ? rest : rest.substr(0, comma));
    if (device.empty()) {
        parse_error_ = true;
        return;
    }
    const std::string device_name{device};

    if (layer < expected_layers_) {
        const auto [it, inserted] = layer_to_device_.emplace(layer, device_name);
        if (!inserted && it->second != device_name) {
            parse_error_ = true;
        }
        return;
    }
    if (layer == expected_layers_) {
        if (output_layer_device_.has_value() && *output_layer_device_ != device_name) {
            parse_error_ = true;
        } else if (!output_layer_device_.has_value()) {
            output_layer_device_ = device_name;
        }
        return;
    }
    if (expected_layers_ > 0) {
        // An index beyond the repeated blocks and the output layer is invalid.
        parse_error_ = true;
    }
}

}  // namespace swarm::initiator::engine
