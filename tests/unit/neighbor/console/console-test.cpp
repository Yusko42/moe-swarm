#include "console/console.hpp"

#include <gtest/gtest.h>
#include <unistd.h>

#include <array>
#include <boost/asio/io_context.hpp>
#include <memory>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "types/types.hpp"

namespace {

class ConsoleActions final : public NeighborConsoleActions {
   public:
    [[nodiscard]] NeighborConsoleStatus status() const override { return snapshot_; }
    void request_leave(bool force) override { leave_requests_.push_back(force); }
    NeighborConsoleStatus& snapshot() { return snapshot_; }
    [[nodiscard]] const std::vector<bool>& leave_requests() const { return leave_requests_; }

   private:
    NeighborConsoleStatus snapshot_;
    std::vector<bool> leave_requests_;
};

class NeighborConsoleTest : public ::testing::Test {
   protected:
    void SetUp() override {
        ASSERT_EQ(::pipe(descriptors_.data()), 0);
        console_ = std::make_unique<NeighborConsole>(context_, actions_, output_, descriptors_.at(0));
        console_->start();
    }

    void TearDown() override {
        console_.reset();
        for (const int descriptor : descriptors_) {
            if (descriptor >= 0) {
                ::close(descriptor);
            }
        }
    }

    void send(std::string_view command) {
        ASSERT_EQ(::write(descriptors_.at(1), command.data(), command.size()), static_cast<ssize_t>(command.size()));
        context_.poll();
    }

    ConsoleActions& actions() { return actions_; }
    [[nodiscard]] std::string text() const { return output_.str(); }
    NeighborConsole& console() { return *console_; }

    void finish_input() {
        ASSERT_EQ(::close(descriptors_.at(1)), 0);
        descriptors_.at(1) = -1;
        context_.run();
    }

    void destroy_console() {
        console_.reset();
        context_.run();
    }

   private:
    boost::asio::io_context context_;
    ConsoleActions actions_;
    std::ostringstream output_;
    std::array<int, 2> descriptors_{-1, -1};
    std::unique_ptr<NeighborConsole> console_;
};

TEST_F(NeighborConsoleTest, StatusPrintsMemoryAndCalculatedBuffers) {
    constexpr auto gib = swarm::types::kGib;
    actions().snapshot() = {.swarm_address = "192.168.1.10:1042",
                            .state = swarm::types::NodeState::Assigned,
                            .provided_bytes = 8 * gib,
                            .used_bytes = 5 * gib,
                            .weights_bytes = 7 * gib / 2,
                            .kv_bytes = gib / 2,
                            .base_bytes = gib / 4};
    send("/status\n");

    EXPECT_EQ(text(),
              "Адрес роя: 192.168.1.10:1042\n"
              "Состояние: В составе\n"
              "Отдано: 8.00 ГБ\n"
              "Занято: 5.00 ГБ\n"
              "Веса: 3.50 ГБ\n"
              "KV: 0.50 ГБ\n"
              "Буферы (оценка): 0.75 ГБ\n");
    EXPECT_TRUE(actions().leave_requests().empty());
}

TEST_F(NeighborConsoleTest, RepeatedLeaveRequestsForcedExit) {
    send("/leave\n/leave\n");

    ASSERT_EQ(actions().leave_requests().size(), 2U);
    EXPECT_FALSE(actions().leave_requests().at(0));
    EXPECT_TRUE(actions().leave_requests().at(1));
}

TEST_F(NeighborConsoleTest, NoticesPrintExactMessagesAndStopInputAfterExit) {
    actions().snapshot().active_answers = 1;
    actions().snapshot().provided_bytes = 8 * swarm::types::kGib;
    console().notify(NeighborConsoleNotice::LeaveWaitingForAnswers);
    console().notify(NeighborConsoleNotice::Left);
    send("/leave\n");
    console().notify(NeighborConsoleNotice::ConnectionLost);

    EXPECT_EQ(text(),
              "Идут ответы пользователям: 1. Выход будет выполнен после них. "
              "Чтобы выйти сразу, введите /leave ещё раз\n"
              "Вы вышли из роя. Память освобождена: 8.00 ГБ\n");
    EXPECT_TRUE(actions().leave_requests().empty());
}

TEST_F(NeighborConsoleTest, EndOfInputRequestsNormalExitOnce) {
    finish_input();

    ASSERT_EQ(actions().leave_requests().size(), 1U);
    EXPECT_FALSE(actions().leave_requests().at(0));
}

TEST_F(NeighborConsoleTest, DestructionCancelsPendingReadWithoutRequestingExit) {
    destroy_console();

    EXPECT_TRUE(actions().leave_requests().empty());
    EXPECT_TRUE(text().empty());
}

}  // namespace
