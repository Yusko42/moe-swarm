#include <gtest/gtest.h>

#include <cstdint>
#include <nlohmann/json.hpp>

#include "http/state_json.hpp"

namespace swarm::initiator::http {
namespace {

TEST(StateJson, SerializesDefaultSnapshot) {
    StateSnapshot snapshot;
    snapshot.address = "192.168.1.10:1042";
    NodeStateEntry node;
    node.name = "initiator";
    node.role = "initiator";
    node.memory_gb = 8.0;
    node.layers = {1, 2, 3};
    node.work_share_pct = 6.25;
    snapshot.nodes.push_back(node);
    snapshot.queue.active = 1;
    snapshot.queue.waiting = 2;
    snapshot.speeds.predicted_tok_s = 3.5;

    const auto json = to_json(snapshot);
    EXPECT_EQ(json.at("state"), "idle");
    EXPECT_EQ(json.at("model_state"), "not_started");
    EXPECT_EQ(json.at("address"), "192.168.1.10:1042");
    EXPECT_TRUE(json.at("deploy_phase").is_null());
    EXPECT_TRUE(json.at("eta_ms").is_null());
    EXPECT_FALSE(json.at("flags").at("rebuild_pending").get<bool>());
    EXPECT_EQ(json.at("nodes").at(0).at("layers"), nlohmann::json::array({1, 2, 3}));
    EXPECT_TRUE(json.at("nodes").at(0).at("rtt_ms").is_null());
    EXPECT_DOUBLE_EQ(json.at("nodes").at(0).at("work_share_pct").get<double>(), 6.25);
    EXPECT_EQ(json.at("queue").at("active"), 1);
    EXPECT_EQ(json.at("queue").at("waiting"), 2);
    EXPECT_DOUBLE_EQ(json.at("speeds").at("predicted_tok_s").get<double>(), 3.5);
    EXPECT_TRUE(json.at("speeds").at("s1_single_pc").is_null());
}

}  // namespace

}  // namespace swarm::initiator::http
