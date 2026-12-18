#include <arpa/inet.h>
#include <gtest/gtest.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "autopilot/autopilot.hpp"
#include "autopilot/autopilot_config.hpp"
#include "dispatcher/chat_dispatcher.hpp"
#include "engine/engine.hpp"
#include "loop/event.hpp"
#include "loop/event_loop.hpp"
#include "loop/timer_service.hpp"
#include "process/cgroup.hpp"
#include "registry/node_registry.hpp"
#include "types/types.hpp"

using namespace std::chrono_literals;

namespace swarm::initiator::autopilot {
namespace {

std::uint16_t pick_free_port() {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        throw std::runtime_error("socket() failed");
    }

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = 0;
    if (::bind(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) {
        ::close(fd);
        throw std::runtime_error("bind() failed");
    }

    socklen_t length = sizeof(address);
    if (::getsockname(fd, reinterpret_cast<sockaddr*>(&address), &length) != 0) {
        ::close(fd);
        throw std::runtime_error("getsockname() failed");
    }

    const auto port = ntohs(address.sin_port);
    ::close(fd);
    return port;
}

std::filesystem::path make_emulator_wrapper(std::uint16_t port, std::string_view scenario) {
    auto path = std::filesystem::temp_directory_path() /
                ("autopilot-emulator-" + std::to_string(std::random_device{}()) + ".sh");
    {
        std::ofstream output(path);
        if (!output) {
            throw std::runtime_error("Cannot create engine emulator wrapper");
        }
        output << "#!/bin/sh\nexec " << PYTHON_EXECUTABLE << " " << EMULATOR_SCRIPT_PATH << " --scenario " << scenario
               << " --port " << port << "\n";
    }
    std::filesystem::permissions(path, std::filesystem::perms::owner_read | std::filesystem::perms::owner_write |
                                           std::filesystem::perms::owner_exec);
    return path;
}

AutopilotConfig make_config(std::uint16_t port) {
    AutopilotConfig config;
    config.model_path = std::filesystem::path(TEST_DATA_DIR) / "gguf" / "two_layers.gguf";
    config.engine_port = port;
    config.timeouts.baseline = 1500ms;
    config.timeouts.measure = 500ms;
    config.timeouts.plan = 500ms;
    config.timeouts.rpc_start = 1500ms;
    config.timeouts.loading_weights = 1500ms;
    config.timeouts.warmup = 1500ms;
    config.timeouts.verify = 3000ms;
    return config;
}

void register_local_initiator(NodeRegistry& registry) {
    registry.register_initiator("integration-agent", "initiator",
                                MemoryBudget{8ULL * 1024 * 1024 * 1024, 8ULL * 1024 * 1024 * 1024},
                                NodeCaps{8, 20'000'000'000ULL});
}

TEST(AutopilotIntegrationTest, SuccessfulDeploymentRunsAllPhasesAndDisbands) {
    try {
        const auto metrics = process::Cgroup::current().read_metrics();
        if (!metrics.limits.memory_max.has_value()) {
            GTEST_SKIP() << "A finite cgroup memory.max is required for the verify phase";
        }
        process::Cgroup::current().reset_memory_peak();
    } catch (const process::CgroupUnavailable& error) {
        GTEST_SKIP() << "A writable cgroup is required for the verify phase: " << error.what();
    }

    const auto port = pick_free_port();
    const auto wrapper = make_emulator_wrapper(port, "normal");
    struct WrapperCleanup {
        std::filesystem::path path;
        ~WrapperCleanup() {
            std::error_code error;
            std::filesystem::remove(path, error);
        }
    } cleanup{wrapper};

    std::unique_ptr<Autopilot> autopilot;
    EventLoop loop{[&autopilot](const Event& event) {
        if (const auto* timer = std::get_if<TimerExpired>(&event); timer != nullptr && autopilot != nullptr) {
            autopilot->on_timer(timer->timer_id, timer->deployment_id);
        }
    }};
    TimerService timers{loop};
    NodeRegistry registry;
    const auto initiator = registry.register_initiator(
        "integration-agent", "initiator", MemoryBudget{8ULL * 1024 * 1024 * 1024, 8ULL * 1024 * 1024 * 1024},
        NodeCaps{8, 20'000'000'000ULL});
    engine::Engine engine{loop, wrapper};
    dispatcher::ChatDispatcher dispatcher{engine};

    auto config = make_config(port);
    config.engine_executable = wrapper;
    Autopilot::Dependencies dependencies;
    dependencies.loop = &loop;
    dependencies.registry = &registry;
    dependencies.engine = &engine;
    dependencies.dispatcher = &dispatcher;
    dependencies.timers = &timers;
    bool shutdown_called = false;
    dependencies.on_shutdown = [&shutdown_called, &loop] {
        shutdown_called = true;
        loop.stop();
    };
    dependencies.placement_probe = [&autopilot, node_id = initiator.node_id]() -> std::optional<PlacementProbeResult> {
        if (autopilot == nullptr) {
            return std::nullopt;
        }
        return PlacementProbeResult{
            .deployment_id = autopilot->deployment_id(),
            .nodes = {{node_id, LayerRange{0, 2}}},
        };
    };
    autopilot = std::make_unique<Autopilot>(std::move(config), std::move(dependencies));

    bool timed_out = false;
    bool reached_ready = false;
    bool rebuild_started = false;
    bool reached_rebuild_ready = false;
    types::DeploymentId initial_deployment_id = 0;
    types::DeploymentId rebuild_deployment_id = 0;
    types::ModelState registry_state_after_rebuild = types::ModelState::NotStarted;
    dispatcher::ModelAvailability dispatcher_state_after_rebuild = dispatcher::ModelAvailability::NotStarted;
    boost::asio::co_spawn(
        loop.ioc(),
        [&]() -> boost::asio::awaitable<void> {
            const auto deadline = std::chrono::steady_clock::now() + 20s;
            while (std::chrono::steady_clock::now() < deadline) {
                if (autopilot->state() == types::SwarmState::Ready && !reached_ready) {
                    reached_ready = true;
                    initial_deployment_id = autopilot->deployment_id();
                    const auto lost_node = registry.join("late-agent", "late-neighbour", NodeRole::Neighbor,
                                                         MemoryBudget{8ULL * 1024 * 1024 * 1024,
                                                                      8ULL * 1024 * 1024 * 1024},
                                                         NodeCaps{8, 20'000'000'000ULL}, "127.0.0.2");
                    EXPECT_TRUE(registry.mark_lost(lost_node.node_id));
                    autopilot->on_node_lost(lost_node.node_id);
                    rebuild_started = true;
                } else if (rebuild_started && !reached_rebuild_ready &&
                           autopilot->state() == types::SwarmState::Ready &&
                           autopilot->deployment_id() > initial_deployment_id) {
                    reached_rebuild_ready = true;
                    rebuild_deployment_id = autopilot->deployment_id();
                    registry_state_after_rebuild = registry.model_state();
                    dispatcher_state_after_rebuild = dispatcher.snapshot().model.availability;
                    autopilot->on_disband();
                }
                if (shutdown_called ||
                    (autopilot->state() == types::SwarmState::Idle && autopilot->last_error_code().has_value())) {
                    loop.stop();
                    co_return;
                }
                boost::asio::steady_timer timer{loop.ioc()};
                timer.expires_after(10ms);
                co_await timer.async_wait(boost::asio::use_awaitable);
            }
            timed_out = true;
            loop.stop();
        },
        boost::asio::detached);

    boost::asio::post(loop.ioc(), [&autopilot] { autopilot->on_start(); });
    loop.run();

    EXPECT_FALSE(timed_out);
    EXPECT_TRUE(reached_ready);
    EXPECT_TRUE(rebuild_started);
    EXPECT_TRUE(reached_rebuild_ready);
    EXPECT_EQ(registry_state_after_rebuild, types::ModelState::Ready);
    EXPECT_EQ(dispatcher_state_after_rebuild, dispatcher::ModelAvailability::Ready);
    EXPECT_TRUE(shutdown_called);
    EXPECT_EQ(autopilot->deployment_id(), rebuild_deployment_id);
    EXPECT_EQ(autopilot->state(), types::SwarmState::Disbanding);
    EXPECT_FALSE(autopilot->last_error_code().has_value());
    EXPECT_EQ(registry.model_state(), types::ModelState::NotStarted);
    EXPECT_EQ(engine.status().rpc_state, types::RpcState::Stopped);
    autopilot.reset();
}

TEST(AutopilotIntegrationTest, EngineProcessCrashReturnsToIdleAndStopsEngine) {
    const auto port = pick_free_port();

    std::unique_ptr<Autopilot> autopilot;
    EventLoop loop{[&autopilot](const Event& event) {
        if (const auto* timer = std::get_if<TimerExpired>(&event); timer != nullptr && autopilot != nullptr) {
            autopilot->on_timer(timer->timer_id, timer->deployment_id);
        }
    }};
    TimerService timers{loop};
    NodeRegistry registry;
    register_local_initiator(registry);
    engine::Engine engine{loop, "/bin/false"};

    auto config = make_config(port);
    config.engine_executable = "/bin/false";
    Autopilot::Dependencies dependencies;
    dependencies.loop = &loop;
    dependencies.registry = &registry;
    dependencies.engine = &engine;
    dependencies.timers = &timers;
    autopilot = std::make_unique<Autopilot>(std::move(config), std::move(dependencies));

    bool timed_out = false;
    boost::asio::co_spawn(
        loop.ioc(),
        [&]() -> boost::asio::awaitable<void> {
            const auto deadline = std::chrono::steady_clock::now() + 10s;
            while (std::chrono::steady_clock::now() < deadline) {
                const auto rpc_state = engine.status().rpc_state;
                const bool engine_stopped =
                    rpc_state == types::RpcState::Absent || rpc_state == types::RpcState::Stopped;
                if (autopilot->state() == types::SwarmState::Idle && autopilot->last_error_code().has_value() &&
                    engine_stopped) {
                    loop.stop();
                    co_return;
                }
                boost::asio::steady_timer timer{loop.ioc()};
                timer.expires_after(10ms);
                co_await timer.async_wait(boost::asio::use_awaitable);
            }
            timed_out = true;
            loop.stop();
        },
        boost::asio::detached);

    boost::asio::post(loop.ioc(), [&autopilot] { autopilot->on_start(); });
    loop.run();

    EXPECT_FALSE(timed_out);
    EXPECT_EQ(autopilot->deployment_id(), 1U);
    EXPECT_EQ(autopilot->state(), types::SwarmState::Idle);
    EXPECT_TRUE(autopilot->last_error_code().has_value());
    EXPECT_EQ(registry.model_state(), types::ModelState::NotStarted);
    EXPECT_TRUE(engine.status().rpc_state == types::RpcState::Absent ||
                engine.status().rpc_state == types::RpcState::Stopped);
    autopilot.reset();
}

}  // namespace
}  // namespace swarm::initiator::autopilot
