#include "console/console.hpp"

#include <gtest/gtest.h>
#include <unistd.h>

#include <array>
#include <boost/asio/io_context.hpp>
#include <memory>
#include <sstream>
#include <string_view>
#include <vector>

namespace {

class ConsoleActions final : public NeighborConsoleActions {
   public:
    NeighborConsoleStatus snapshot;
    std::vector<bool> leave_requests;

    [[nodiscard]] NeighborConsoleStatus status() const override { return snapshot; }
    void request_leave(bool force) override { leave_requests.push_back(force); }
};

class NeighborConsoleTest : public ::testing::Test {
   protected:
    void SetUp() override {
        ASSERT_EQ(::pipe(descriptors.data()), 0);
        console = std::make_unique<NeighborConsole>(context, actions, output, descriptors.at(0));
        console->start();
    }

    void TearDown() override {
        console.reset();
        for (const int descriptor : descriptors) {
            if (descriptor >= 0) {
                ::close(descriptor);
            }
        }
    }

    void send(std::string_view command) {
        ASSERT_EQ(::write(descriptors.at(1), command.data(), command.size()), static_cast<ssize_t>(command.size()));
        context.poll();
    }

    boost::asio::io_context context;
    ConsoleActions actions;
    std::ostringstream output;
    std::array<int, 2> descriptors{-1, -1};
    std::unique_ptr<NeighborConsole> console;
};

TEST_F(NeighborConsoleTest, StatusPrintsMemoryAndCalculatedBuffers) {
    constexpr auto gib = swarm::types::kGib;
    actions.snapshot = {.swarm_address = "192.168.1.10:1042",
                        .state = swarm::types::NodeState::Assigned,
                        .provided_bytes = 8 * gib,
                        .used_bytes = 5 * gib,
                        .weights_bytes = 7 * gib / 2,
                        .kv_bytes = gib / 2,
                        .base_bytes = gib / 4};
    send("/status\n");

    EXPECT_EQ(output.str(),
              "Адрес роя: 192.168.1.10:1042\n"
              "Состояние: В составе\n"
              "Отдано: 8.00 ГБ\n"
              "Занято: 5.00 ГБ\n"
              "Веса: 3.50 ГБ\n"
              "KV: 0.50 ГБ\n"
              "Буферы (оценка): 0.75 ГБ\n");
    EXPECT_TRUE(actions.leave_requests.empty());
}

TEST_F(NeighborConsoleTest, RepeatedLeaveRequestsForcedExit) {
    send("/leave\n/leave\n");

    ASSERT_EQ(actions.leave_requests.size(), 2U);
    EXPECT_FALSE(actions.leave_requests.at(0));
    EXPECT_TRUE(actions.leave_requests.at(1));
}

TEST_F(NeighborConsoleTest, NoticesPrintExactMessagesAndStopInputAfterExit) {
    actions.snapshot.active_answers = 1;
    actions.snapshot.provided_bytes = 8 * swarm::types::kGib;
    console->notify(NeighborConsoleNotice::LeaveWaitingForAnswers);
    console->notify(NeighborConsoleNotice::Left);
    send("/leave\n");
    console->notify(NeighborConsoleNotice::ConnectionLost);

    EXPECT_EQ(output.str(),
              "Идут ответы пользователям: 1. Выход будет выполнен после них. "
              "Чтобы выйти сразу, введите /leave ещё раз\n"
              "Вы вышли из роя. Память освобождена: 8.00 ГБ\n");
    EXPECT_TRUE(actions.leave_requests.empty());
}

TEST_F(NeighborConsoleTest, EndOfInputRequestsNormalExitOnce) {
    ASSERT_EQ(::close(descriptors.at(1)), 0);
    descriptors.at(1) = -1;
    context.run();

    ASSERT_EQ(actions.leave_requests.size(), 1U);
    EXPECT_FALSE(actions.leave_requests.at(0));
}

TEST_F(NeighborConsoleTest, DestructionCancelsPendingReadWithoutRequestingExit) {
    console.reset();
    context.run();

    EXPECT_TRUE(actions.leave_requests.empty());
    EXPECT_TRUE(output.str().empty());
}

}  // namespace
