#include "console/console.hpp"

#include <gtest/gtest.h>
#include <unistd.h>

#include <array>
#include <boost/asio/io_context.hpp>
#include <memory>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "types/types.hpp"

namespace swarm::neighbor {
namespace {

class ConsoleActions final : public NeighborConsoleActions {
   public:
    [[nodiscard]] NeighborConsoleStatus status() const override { return snapshot_; }
    void request_leave(bool force) override {
        leave_requests_.push_back(force);
        if (std::exchange(fail_next_leave_, false)) {
            throw std::runtime_error("ошибка выхода");
        }
    }
    void fail_next_leave() { fail_next_leave_ = true; }
    NeighborConsoleStatus& snapshot() { return snapshot_; }
    [[nodiscard]] const std::vector<bool>& leave_requests() const { return leave_requests_; }

   private:
    NeighborConsoleStatus snapshot_;
    std::vector<bool> leave_requests_;
    bool fail_next_leave_ = false;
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

struct NoticeCase {
    NeighborConsoleNotice notice;
    swarm::types::ModelState model_state;
    const char* expected;
    bool terminal;
};

class NeighborConsoleNoticeTest : public NeighborConsoleTest, public ::testing::WithParamInterface<NoticeCase> {};

TEST_P(NeighborConsoleNoticeTest, PrintsExactMessageAndStopsInputForTerminalEvents) {
    const auto& scenario = GetParam();
    actions().snapshot() = {.swarm_address = "192.168.1.10:1042",
                            .model_state = scenario.model_state,
                            .provided_bytes = 8 * swarm::types::kGib,
                            .used_bytes = 5 * swarm::types::kGib,
                            .weights_bytes = std::nullopt,
                            .kv_bytes = std::nullopt,
                            .base_bytes = std::nullopt,
                            .active_answers = 1};
    console().notify(scenario.notice);
    EXPECT_EQ(text(), scenario.expected);
    if (scenario.terminal) {
        send("/leave\n");
        console().notify(NeighborConsoleNotice::Connected);
        EXPECT_EQ(text(), scenario.expected);
        EXPECT_TRUE(actions().leave_requests().empty());
    }
}

INSTANTIATE_TEST_SUITE_P(
    AgentNotices, NeighborConsoleNoticeTest,
    ::testing::Values(NoticeCase{NeighborConsoleNotice::Connected, swarm::types::ModelState::NotStarted,
                                 "Вы в рое 192.168.1.10:1042. Отдано 8.00 ГБ, занято 5.00 ГБ\n"
                                 "Узел подключён. Ожидание запуска модели\n",
                                 false},
                      NoticeCase{NeighborConsoleNotice::Connected, swarm::types::ModelState::Ready,
                                 "Вы в рое 192.168.1.10:1042. Отдано 8.00 ГБ, занято 5.00 ГБ\n", false},
                      NoticeCase{NeighborConsoleNotice::ConnectionFailed, swarm::types::ModelState::NotStarted,
                                 "Рой по адресу 192.168.1.10:1042 не отвечает. Проверьте адрес и сеть\n", true},
                      NoticeCase{NeighborConsoleNotice::JoinWaitingForAnswers, swarm::types::ModelState::Answering,
                                 "Узел будет включён в работу после текущих ответов\n", false},
                      NoticeCase{NeighborConsoleNotice::JoinWaitingForPlacement, swarm::types::ModelState::Placing,
                                 "Подключение завершится после размещения модели\n", false},
                      NoticeCase{NeighborConsoleNotice::LeaveWaitingForAnswers, swarm::types::ModelState::Answering,
                                 "Идут ответы пользователям: 1. Выход будет выполнен после них. "
                                 "Чтобы выйти сразу, введите /leave ещё раз\n",
                                 false},
                      NoticeCase{NeighborConsoleNotice::LeaveWaitingForPlacement, swarm::types::ModelState::Placing,
                                 "Идёт размещение модели. Выход будет выполнен после него\n", false},
                      NoticeCase{NeighborConsoleNotice::Left, swarm::types::ModelState::Ready,
                                 "Вы вышли из роя. Память освобождена: 8.00 ГБ\n", true},
                      NoticeCase{NeighborConsoleNotice::Disbanded, swarm::types::ModelState::NotStarted,
                                 "Рой расформирован Инициатором. Память освобождена\n", true},
                      NoticeCase{NeighborConsoleNotice::ConnectionLost, swarm::types::ModelState::Ready,
                                 "Связь с роем потеряна. Память освобождена\n", true}));

TEST_F(NeighborConsoleTest, StatusWithoutMemoryMeasurementsPrintsNoData) {
    actions().snapshot() = {.swarm_address = "192.168.1.10:1042",
                            .state = swarm::types::NodeState::Idle,
                            .provided_bytes = 8 * swarm::types::kGib,
                            .used_bytes = std::nullopt,
                            .weights_bytes = std::nullopt,
                            .kv_bytes = std::nullopt,
                            .base_bytes = std::nullopt};
    send("/status\n");
    EXPECT_EQ(text(),
              "Адрес роя: 192.168.1.10:1042\n"
              "Состояние: Подключен\n"
              "Отдано: 8.00 ГБ\n"
              "Занято: нет данных\n"
              "Веса: нет данных\n"
              "KV: нет данных\n"
              "Буферы (оценка): нет данных\n");
}

TEST_F(NeighborConsoleTest, StatusDistinguishesZeroMemoryFromMissingMeasurements) {
    actions().snapshot() = {.swarm_address = "192.168.1.10:1042",
                            .state = swarm::types::NodeState::Idle,
                            .provided_bytes = 8 * swarm::types::kGib,
                            .used_bytes = 0,
                            .weights_bytes = 0,
                            .kv_bytes = std::nullopt,
                            .base_bytes = 0};
    send("/status\n");
    EXPECT_EQ(text(),
              "Адрес роя: 192.168.1.10:1042\n"
              "Состояние: Подключен\n"
              "Отдано: 8.00 ГБ\n"
              "Занято: 0.00 ГБ\n"
              "Веса: 0.00 ГБ\n"
              "KV: нет данных\n"
              "Буферы (оценка): нет данных\n");
}

TEST_F(NeighborConsoleTest, FailedFirstLeaveDoesNotMakeNextRequestForced) {
    actions().fail_next_leave();
    send("/leave\n/leave\n/leave\n");
    EXPECT_EQ(actions().leave_requests(), (std::vector<bool>{false, false, true}));
    EXPECT_EQ(text(), "Не удалось выполнить команду: ошибка выхода\n");
}

TEST_F(NeighborConsoleTest, FailedForcedLeaveKeepsPreviouslyAcceptedLeaveRequest) {
    send("/leave\n");
    actions().fail_next_leave();
    send("/leave\n/leave\n");
    EXPECT_EQ(actions().leave_requests(), (std::vector<bool>{false, true, true}));
    EXPECT_EQ(text(), "Не удалось выполнить команду: ошибка выхода\n");
}

}  // namespace
}  // namespace swarm::neighbor
