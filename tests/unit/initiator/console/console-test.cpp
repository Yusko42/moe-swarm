#include "console/console.hpp"

#include <gmock/gmock.h>
#include <gtest/gtest.h>
#include <unistd.h>

#include <array>
#include <sstream>

#include "autopilot/autopilot.hpp"
#include "console/messages.hpp"
#include "engine/engine.hpp"
#include "http/registry_backend.hpp"
#include "http/stubs.hpp"
#include "registry/node_registry.hpp"

namespace swarm::initiator::console {
namespace {

using testing::HasSubstr;

TEST(ConsoleReader, PostsRawLinesBeforeShutdownAndDoesNotBlockTheLoop) {
    std::vector<std::string> lines;
    bool shutdown = false;
    EventLoop loop{[&](const Event& event) {
        if (const auto* command = std::get_if<ConsoleCommand>(&event)) {
            EXPECT_FALSE(shutdown);
            lines.push_back(command->line);
        } else {
            EXPECT_TRUE(std::holds_alternative<ShutdownRequested>(event));
            shutdown = true;
            loop.stop();
        }
    }};
    std::array<int, 2> pipe_fds{};
    ASSERT_EQ(::pipe(pipe_fds.data()), 0);
    ConsoleReader reader{loop};
    reader.start(pipe_fds[0]);
    ::close(pipe_fds[0]);
    ASSERT_EQ(::write(pipe_fds[1], "/sta", 4), 4);
    loop.ioc().poll();
    EXPECT_TRUE(lines.empty());
    constexpr std::string_view rest = "rt\r\n/status\n\n/unknown arg \n/disband";
    ASSERT_EQ(::write(pipe_fds[1], rest.data(), rest.size()), static_cast<ssize_t>(rest.size()));
    ::close(pipe_fds[1]);
    loop.run();
    EXPECT_TRUE(shutdown);
    EXPECT_THAT(lines, testing::ElementsAre("/start", "/status", "", "/unknown arg ", "/disband"));
}

TEST(ConsoleReader, EmptyInputPostsOnlyShutdown) {
    EventLoop loop{[&](const Event& event) {
        EXPECT_TRUE(std::holds_alternative<ShutdownRequested>(event));
        loop.stop();
    }};
    std::array<int, 2> pipe_fds{};
    ASSERT_EQ(::pipe(pipe_fds.data()), 0);
    ::close(pipe_fds[1]);
    ConsoleReader{loop}.start(pipe_fds[0]);
    ::close(pipe_fds[0]);
    loop.run();
}

TEST(Console, DispatchesExactCommandsAndPrintsCallbackMessagesOnce) {
    std::ostringstream out;
    http::StubStateProvider state;
    EventLoop loop{[](const Event&) {}};
    engine::Engine engine{loop};
    dispatcher::ChatDispatcher chat{engine};
    autopilot::Autopilot::Dependencies deps;
    deps.loop = &loop;
    deps.dispatcher = &chat;
    deps.engine = &engine;
    deps.on_console_message = [&](std::string_view text) {
        if (text == messages::kDisbanded) {
            EXPECT_EQ(chat.snapshot().model.availability, dispatcher::ModelAvailability::Disbanding);
        }
        write_message(out, text);
    };
    deps.on_shutdown = [&loop]() { loop.stop(); };
    autopilot::Autopilot pilot{{}, deps};
    handle_command({"/start"}, pilot, state, out);
    handle_command({"/start now"}, pilot, state, out);
    handle_command({"/disband"}, pilot, state, out);
    EXPECT_EQ(pilot.state(), types::SwarmState::Disbanding);
    handle_command({"/disband"}, pilot, state, out);
    handle_command({"/start"}, pilot, state, out);
    loop.run();
    write_message(out, "Модель уже запущена\n");
    EXPECT_EQ(out.str(),
              "Начало развёртывания\n"
              "Замер скорости одного ПК\n"
              "Один ПК: не измерено\n"
              "Неизвестная команда: /start now\n"
              "Рой уже завершается\n"
              "Ожидание подтверждений роспуска\n"
              "Рой расформирован\n"
              "Модель уже запущена\n");
}

TEST(Console, StatusReadsFreshRegistryDataAndOmitsUnknownDeploymentMetrics) {
    NodeRegistry registry;
    registry.register_initiator("local", "pc1", {.limit_bytes = 8 * types::kGib}, {});
    http::RegistryStateProvider state{registry, [] { return "192.168.1.1:1042"; }, nullptr, 24};
    autopilot::Autopilot pilot{{}, {}};
    std::ostringstream out;
    handle_command({"/status"}, pilot, state, out);
    EXPECT_THAT(out.str(), HasSubstr("Адрес: 192.168.1.1:1042"));
    EXPECT_THAT(out.str(), HasSubstr("Модель: не запущена"));
    EXPECT_THAT(out.str(), HasSubstr("pc1 | Инициатор | 8 | — | — | — | Подключен"));
    EXPECT_THAT(out.str(), HasSubstr("Прогноз: — т/с\nФакт: — т/с\nПоследний ответ: — т/с"));
    EXPECT_THAT(out.str(), testing::Not(HasSubstr("Фаза:")));
    EXPECT_THAT(out.str(), testing::Not(HasSubstr("Осталось:")));

    const auto node = registry.join("remote", "pc2", 4 * types::kGib, "192.168.1.2");
    registry.set_model_state(ModelState::Ready);
    ASSERT_TRUE(registry.mark_verified(node.node_id, 1, {.first = 0, .end = 24}));
    ASSERT_TRUE(registry.mark_lost(node.node_id));
    out.str("");
    handle_command({"/status"}, pilot, state, out);
    EXPECT_THAT(out.str(), HasSubstr("pc2 | Сосед | 4 | 0–23 | — | 100 | Недоступен"));
}

TEST(Console, StatusShowsQueueSpeedsAndPublishedProgress) {
    http::StateSnapshot snapshot;
    snapshot.deploy_phase = "loading_weights";
    snapshot.progress.push_back({.node_id = "n1", .name = "pc1", .progress_pct = 37});
    snapshot.eta_ms = 0;
    snapshot.queue = {.active = 1, .waiting = 3};
    snapshot.speeds = {.s1_single_pc = 1.5,
                       .baseline_mode = "ram_and_ssd",
                       .predicted_tok_s = 3.2,
                       .actual_tok_s = 3.1,
                       .last_answer_tok_s = 2.9};
    http::StubStateProvider state{snapshot};
    autopilot::Autopilot pilot{{}, {}};
    std::ostringstream out;
    handle_command({"/status"}, pilot, state, out);
    EXPECT_THAT(out.str(), HasSubstr("Фаза: loading_weights\n  pc1: 37%\nОсталось: 0 мс"));
    EXPECT_THAT(out.str(), HasSubstr("Один ПК: 1.5 т/с\nРежим одного ПК: RAM + SSD (mmap)"));
    EXPECT_THAT(out.str(), HasSubstr("Прогноз: 3.2 т/с\nФакт: 3.1 т/с\nПоследний ответ: 2.9 т/с"));
    EXPECT_THAT(out.str(), HasSubstr("Активных запросов: 1. В очереди: 3"));
}

TEST(Console, HelpListsAvailableCommands) {
    std::ostringstream out;
    http::StubStateProvider state;
    autopilot::Autopilot pilot{{}, {}};
    handle_command({"/help"}, pilot, state, out);
    EXPECT_EQ(out.str(), std::string{messages::kHelp} + "\n");
    EXPECT_THAT(out.str(), HasSubstr("/start"));
    EXPECT_THAT(out.str(), HasSubstr("/status"));
    EXPECT_THAT(out.str(), HasSubstr("/disband"));
    EXPECT_THAT(out.str(), HasSubstr("/help"));
}

TEST(Console, FormatsInitiatorNotifications) {
    EXPECT_EQ(messages::joined("pc2", 8), "Подключился узел pc2: 8 ГБ");
    EXPECT_EQ(messages::left("pc2"), "Узел pc2 вышел из роя");
    EXPECT_EQ(messages::ready(4.5, "pc1:1042"), "Модель готова. Скорость генерации 4.5 т/с. Чат: http://pc1:1042");
    EXPECT_EQ(messages::kAlreadyStarted, "Модель уже запущена");
    EXPECT_EQ(messages::restart_placement("pc2"), "Узел pc2 недоступен. Размещение начато заново");
    EXPECT_EQ(messages::probe_timeout("pc2"), "Модель не отвечает: узел pc2");
    EXPECT_EQ(messages::insufficient_memory(20, 16),
              "Недостаточно оперативной памяти роя: требуется 20 ГБ, предоставлено 16 ГБ");
    EXPECT_EQ(messages::lost_without_capacity("pc2"),
              "Узел pc2 недоступен. Недостаточно оперативной памяти для продолжения работы модели");
    EXPECT_EQ(messages::kCannotPlace, "Недостаточно оперативной памяти для размещения модели");
    EXPECT_EQ(messages::kCannotContinue, "Недостаточно оперативной памяти для продолжения работы модели");
    EXPECT_EQ(messages::not_notified("pc2"), "Узел pc2 недоступен, о роспуске не уведомлён");
}

}  // namespace
}  // namespace swarm::initiator::console
