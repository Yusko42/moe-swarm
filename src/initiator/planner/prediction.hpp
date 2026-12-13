#pragma once

#include <vector>

#include "model_profile.hpp"
#include "types/types.hpp"

namespace swarm::planner {

    struct PredictionProfile {
        std::vector<types::Bytes> active_weights_by_layer;
        types::Bytes logits_bytes = 0;
    };

    // Use the same GGUF header that was passed to build_profile().
    [[nodiscard]] PredictionProfile build_prediction_profile(const GgufHeader& header, const ModelProfile& model);

}  // namespace swarm::planner