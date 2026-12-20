#pragma once  // NOLINT(llvm-header-guard)

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>

#include "types/types.hpp"

namespace swarm::initiator::engine {

// Incremental parser for llama-server placement diagnostics (pinned revision,
// -lv 5):
//   "llama_prepare_model_devices: using device RPC0 (127.0.0.1:50062) ..."
//   "load_tensors: layer   0 assigned to device CPU, is_swa = 0"
//
// The parser consumes arbitrary byte chunks, ignores unrelated debug output,
// bounds memory per line, and keeps the output layer (layer index
// expected_layers) separate from repeated block layers [0, expected_layers).
class PlacementLogParser {
   public:
    static constexpr std::size_t kDefaultMaxLineLength = std::size_t{8} * 1024U;

    // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): constructor config fields are positional and documented.
    explicit PlacementLogParser(std::uint16_t expected_layers = 0, types::DeploymentId deployment_id = 0,
                                std::size_t max_line_length = kDefaultMaxLineLength);

    // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): reset mirrors the constructor config fields.
    void reset(std::uint16_t expected_layers, types::DeploymentId deployment_id = 0);
    void set_expected_layers(std::uint16_t expected_layers);

    void feed(std::string_view bytes);
    // Process a trailing line not terminated by '\n' (e.g. at pipe EOF).
    void finish();

    [[nodiscard]] bool complete() const noexcept;
    [[nodiscard]] bool parse_error() const noexcept { return parse_error_; }
    [[nodiscard]] bool has_error() const noexcept { return parse_error_; }
    [[nodiscard]] bool failed() const noexcept { return parse_error_; }
    [[nodiscard]] std::uint16_t expected_layers() const noexcept { return expected_layers_; }
    [[nodiscard]] types::DeploymentId deployment_id() const noexcept { return deployment_id_; }

    [[nodiscard]] const std::map<std::uint16_t, std::string>& layer_to_device() const noexcept {
        return layer_to_device_;
    }
    [[nodiscard]] const std::map<std::uint16_t, std::string>& layers() const noexcept { return layer_to_device_; }
    [[nodiscard]] const std::optional<std::string>& output_layer_device() const noexcept {
        return output_layer_device_;
    }
    [[nodiscard]] const std::map<std::string, std::string>& device_endpoints() const noexcept {
        return device_endpoints_;
    }
    [[nodiscard]] std::optional<std::string> endpoint_for_device(std::string_view device) const;

   private:
    void process_line(std::string_view line);
    void handle_using_device(std::string_view line, std::size_t position);
    void handle_layer_assignment(std::string_view line, std::size_t position);

    std::uint16_t expected_layers_ = 0;
    types::DeploymentId deployment_id_ = 0;
    std::size_t max_line_length_ = kDefaultMaxLineLength;
    std::string line_;
    bool discarding_line_ = false;
    bool parse_error_ = false;
    std::map<std::uint16_t, std::string> layer_to_device_;
    std::optional<std::string> output_layer_device_;
    std::map<std::string, std::string> device_endpoints_;
};

}  // namespace swarm::initiator::engine
