#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <string>

#include "fakes.hpp"

namespace swarm::initiator::dispatcher::test {
namespace {

TEST(DispatcherIdempotencyTest, DuplicateRequestReturnsSameAcceptedResult) {
    Harness harness;
    harness.dispatcher.set_model_status(ModelStatus{.availability = ModelAvailability::Placing});

    const auto request = make_request(uuid_for(1));
    const auto first = harness.dispatcher.submit(request);
    ASSERT_EQ(first.status, SubmitStatus::Accepted);
    EXPECT_EQ(harness.dispatcher.snapshot().waiting, 1U);

    const auto duplicate = harness.dispatcher.submit(request);
    EXPECT_EQ(duplicate.status, SubmitStatus::Duplicate);
    EXPECT_EQ(duplicate.request_id_text, first.request_id_text);
    EXPECT_EQ(duplicate.events_url, first.events_url);
    EXPECT_EQ(harness.dispatcher.snapshot().waiting, 1U);
}

TEST(DispatcherIdempotencyTest, ConflictingBodyForSameRequestIdIsRejected) {
    Harness harness;
    harness.dispatcher.set_model_status(ModelStatus{.availability = ModelAvailability::Placing});

    const auto first = harness.dispatcher.submit(make_request(uuid_for(1), std::nullopt, "first"));
    ASSERT_EQ(first.status, SubmitStatus::Accepted);

    const auto conflict = harness.dispatcher.submit(make_request(uuid_for(1), std::nullopt, "second"));
    EXPECT_EQ(conflict.status, SubmitStatus::ProtocolError);
    EXPECT_EQ(harness.dispatcher.snapshot().waiting, 1U);
}

TEST(DispatcherIdempotencyTest, TerminalRecordSurvivesForTenMinutes) {
    Harness harness;
    harness.dispatcher.set_model_status(ModelStatus{.availability = ModelAvailability::Placing});

    const auto request = make_request(uuid_for(1));
    const auto first = harness.dispatcher.submit(request);
    ASSERT_EQ(first.status, SubmitStatus::Accepted);
    EXPECT_EQ(harness.dispatcher.cancel(first.request_id), CancelStatus::CancelledWaiting);

    auto duplicate = harness.dispatcher.submit(request);
    EXPECT_EQ(duplicate.status, SubmitStatus::Duplicate);
    EXPECT_EQ(duplicate.attempt, 1);

    harness.clock.advance(std::chrono::seconds{601});
    harness.dispatcher.on_tick(harness.clock.now);

    const auto accepted_again = harness.dispatcher.submit(request);
    EXPECT_EQ(accepted_again.status, SubmitStatus::Accepted);
    EXPECT_EQ(harness.dispatcher.snapshot().waiting, 1U);
}

TEST(DispatcherIdempotencyTest, TtlDoesNotExpireActiveOrQueuedRequests) {
    Harness harness;
    harness.dispatcher.set_model_status(ModelStatus{.availability = ModelAvailability::Placing});

    const auto request = make_request(uuid_for(1));
    ASSERT_EQ(harness.dispatcher.submit(request).status, SubmitStatus::Accepted);

    harness.clock.advance(std::chrono::seconds{601});
    harness.dispatcher.on_tick(harness.clock.now);

    EXPECT_EQ(harness.dispatcher.submit(request).status, SubmitStatus::Duplicate);
    EXPECT_EQ(harness.dispatcher.snapshot().waiting, 1U);
}

}  // namespace
}  // namespace swarm::initiator::dispatcher::test
