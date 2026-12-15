#include <gtest/gtest.h>

#include <memory>

#include <boost/asio/cancellation_signal.hpp>

#include "engine/generation_handle.hpp"

namespace swarm::initiator::engine {
namespace {

TEST(EngineGenerationHandle, CancelEmitsSignalOnce) {
    auto state = std::make_shared<GenerationState>();
    int fired = 0;
    state->signal.slot().assign([&fired](boost::asio::cancellation_type) { ++fired; });

    EngineGenerationHandle handle{state};
    handle.cancel();
    handle.cancel();
    handle.cancel();

    EXPECT_EQ(fired, 1);
    EXPECT_TRUE(state->cancelled.load());
}

TEST(EngineGenerationHandle, CancelWithoutSubscriberIsSafe) {
    auto state = std::make_shared<GenerationState>();
    EngineGenerationHandle handle{state};

    EXPECT_NO_THROW(handle.cancel());
    EXPECT_TRUE(state->cancelled.load());
}

TEST(EngineGenerationHandle, CancelBeforeSlotAssignedSetsFlagOnly) {
    // cancellation_signal is not retroactive: a slot assigned after emit()
    // will not fire. The engine coroutine must check `cancelled` explicitly
    // at safe points — documented in generation_state.hpp.
    auto state = std::make_shared<GenerationState>();
    EngineGenerationHandle handle{state};

    handle.cancel();

    int fired = 0;
    state->signal.slot().assign([&fired](boost::asio::cancellation_type) { ++fired; });

    EXPECT_EQ(fired, 0);
    EXPECT_TRUE(state->cancelled.load());
}

TEST(EngineGenerationHandle, SignalSlotReceivesAllTypes) {
    auto state = std::make_shared<GenerationState>();
    boost::asio::cancellation_type received{};
    bool fired = false;
    state->signal.slot().assign([&](boost::asio::cancellation_type type) {
        received = type;
        fired = true;
    });

    EngineGenerationHandle handle{state};
    handle.cancel();

    EXPECT_TRUE(fired);
    EXPECT_EQ(received, boost::asio::cancellation_type::all);
}

}  // namespace
}  // namespace swarm::initiator::engine