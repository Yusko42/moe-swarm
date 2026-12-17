#include "auth/session.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>

namespace swarm::auth {
namespace {
types::Uuid id(std::uint8_t last) {
    types::Uuid value{};
    value[6] = 0x40;
    value[8] = 0x80;
    value.back() = last;
    return value;
}

TEST(AuthSessionTest, IssuesStaticTokenAndBindsSession) {
    AuthSessionStore store(id(1));
    const auto credentials = store.issue(id(2));
    EXPECT_EQ(credentials.token.size(), 64U);
    EXPECT_TRUE(std::ranges::all_of(credentials.token,
                                    [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); }));
    const auto bound = store.bind(id(2), credentials.token);
    if (!bound.has_value()) {
        FAIL() << "Выданный токен должен привязываться к сессии";
    }
    EXPECT_EQ(*bound, credentials.session);
    EXPECT_TRUE(store.validate(*bound, credentials.token));
    EXPECT_EQ(store.bind(id(2), credentials.token), bound);
}

TEST(AuthSessionTest, RejectsUnknownNodeAndWrongToken) {
    AuthSessionStore store(id(1));
    const auto credentials = store.issue(id(2));
    EXPECT_FALSE(store.bind(id(3), credentials.token));
    EXPECT_FALSE(store.bind(id(2), ""));
    ASSERT_FALSE(credentials.token.empty());
    auto wrong = credentials.token;
    wrong.front() = wrong.front() == 'a' ? 'b' : 'a';
    EXPECT_FALSE(store.bind(id(2), wrong));
    EXPECT_FALSE(store.validate(credentials.session, wrong));
}

TEST(AuthSessionTest, RejectsForeignSessionIdentifiersAndGeneration) {
    AuthSessionStore store(id(1));
    const auto credentials = store.issue(id(2));
    auto foreign = credentials.session;
    foreign.swarm_id = id(4);
    EXPECT_FALSE(store.validate(foreign, credentials.token));
    foreign = credentials.session;
    foreign.node_id = id(3);
    EXPECT_FALSE(store.validate(foreign, credentials.token));
    foreign = credentials.session;
    ++foreign.generation;
    EXPECT_FALSE(store.validate(foreign, credentials.token));
}

TEST(AuthSessionTest, ReissueInvalidatesOldBindingEvenWithNewToken) {
    AuthSessionStore store(id(1));
    const auto old = store.issue(id(2));
    const auto fresh = store.issue(id(2));
    EXPECT_GT(fresh.session.generation, old.session.generation);
    EXPECT_NE(fresh.token, old.token);
    EXPECT_FALSE(store.bind(id(2), old.token));
    EXPECT_FALSE(store.validate(old.session, old.token));
    EXPECT_FALSE(store.validate(old.session, fresh.token));
    EXPECT_TRUE(store.validate(fresh.session, fresh.token));
}

TEST(AuthSessionTest, KeepsNodeSessionsIndependent) {
    AuthSessionStore store(id(1));
    const auto first = store.issue(id(2));
    const auto second = store.issue(id(3));
    EXPECT_FALSE(store.bind(id(2), second.token));
    EXPECT_FALSE(store.validate(first.session, second.token));
    EXPECT_TRUE(store.validate(first.session, first.token));
    EXPECT_TRUE(store.validate(second.session, second.token));
}

TEST(AuthSessionTest, RevokeDoesNotReactivateOldBindingAfterReissue) {
    AuthSessionStore store(id(1));
    const auto old = store.issue(id(2));
    EXPECT_TRUE(store.revoke(id(2)));
    EXPECT_FALSE(store.revoke(id(2)));
    EXPECT_FALSE(store.bind(id(2), old.token));
    EXPECT_FALSE(store.validate(old.session, old.token));
    const auto fresh = store.issue(id(2));
    EXPECT_FALSE(store.validate(old.session, fresh.token));
    EXPECT_TRUE(store.validate(fresh.session, fresh.token));
}

TEST(AuthSessionTest, ClearRevokesAllNodesAndPreservesGeneration) {
    AuthSessionStore store(id(1));
    const auto first = store.issue(id(2));
    const auto second = store.issue(id(3));
    store.clear();
    store.clear();
    EXPECT_FALSE(store.bind(id(2), first.token));
    EXPECT_FALSE(store.bind(id(3), second.token));
    EXPECT_FALSE(store.validate(second.session, second.token));
    const auto fresh = store.issue(id(2));
    EXPECT_GT(fresh.session.generation, second.session.generation);
    EXPECT_FALSE(store.validate(first.session, fresh.token));
}
}  // namespace
}  // namespace swarm::auth
