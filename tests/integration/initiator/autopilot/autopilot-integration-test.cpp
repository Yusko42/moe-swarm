#include <arpa/inet.h>
#include <gtest/gtest.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/redirect_error.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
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
#include "autopilot/engine_placement_probe.hpp"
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

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): test helper mirrors emulator CLI options.
std::filesystem::path make_emulator_wrapper(std::uint16_t port, std::string_view scenario,
                                            const std::vector<std::string>& extra_args = {}) {
    auto path = std::filesystem::temp_directory_path() /
                ("autopilot-emulator-" + std::to_string(std::random_device{}()) + ".sh");
    {
        std::ofstream output(path);
        if (!output) {
            throw std::runtime_error("Cannot create engine emulator wrapper");
        }
        output << "#!/bin/sh\nexec " << PYTHON_EXECUTABLE << " " << EMULATOR_SCRIPT_PATH << " --scenario " << scenario
               << " --port " << port;
        for (const auto& arg : extra_args) {
            output << " " << arg;
        }
        output << " \"$@\"\n";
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
    autopilot::EnginePlacementProbe placement_probe{engine, registry};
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
    dependencies.placement_probe = [&placement_probe] { return placement_probe.probe(); };
    dependencies.placement_probe_status = [&placement_probe] { return placement_probe.probe_status(); };
    dependencies.placement_probe_failure_reason = [&placement_probe] { return placement_probe.failure_reason(); };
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
                    const auto lost_node =
                        registry.join("late-agent", "late-neighbour", NodeRole::Neighbor,
                                      MemoryBudget{8ULL * 1024 * 1024 * 1024, 8ULL * 1024 * 1024 * 1024},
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

class AutopilotPlacementFailureTest : public ::testing::Test {
   protected:
    void SetUp() override {
        try {
            const auto metrics = process::Cgroup::current().read_metrics();
            if (!metrics.limits.memory_max.has_value()) {
                GTEST_SKIP() << "A finite cgroup memory.max is required for deployment phases";
            }
            process::Cgroup::current().reset_memory_peak();
        } catch (const process::CgroupUnavailable& error) {
            GTEST_SKIP() << "A writable cgroup is required for deployment phases: " << error.what();
        }
    }

    struct FailureOutcome {
        bool timed_out = false;
        bool reached_ready = false;
        std::optional<types::ErrorCode> error_code;
        std::chrono::milliseconds total_elapsed{0};
    };

    FailureOutcome expect_placement_failure(const std::vector<std::string>& extra_args,
                                            std::chrono::milliseconds verify_timeout = 600ms,
                                            bool corrupt_deployment_id = false) {
        const auto port = pick_free_port();
        const auto wrapper = make_emulator_wrapper(port, "normal", extra_args);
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
        register_local_initiator(registry);
        engine::Engine engine{loop, wrapper};
        autopilot::EnginePlacementProbe placement_probe{engine, registry};
        dispatcher::ChatDispatcher dispatcher{engine};

        auto config = make_config(port);
        config.engine_executable = wrapper;
        config.timeouts.verify = verify_timeout;
        Autopilot::Dependencies dependencies;
        dependencies.loop = &loop;
        dependencies.registry = &registry;
        dependencies.engine = &engine;
        dependencies.dispatcher = &dispatcher;
        dependencies.timers = &timers;
        dependencies.placement_probe = [&placement_probe, corrupt_deployment_id] {
            auto result = placement_probe.probe();
            if (result.has_value() && corrupt_deployment_id) {
                result->deployment_id += 1;
            }
            return result;
        };
        dependencies.placement_probe_status = [&placement_probe] { return placement_probe.probe_status(); };
        dependencies.placement_probe_failure_reason = [&placement_probe] { return placement_probe.failure_reason(); };
        autopilot = std::make_unique<Autopilot>(std::move(config), std::move(dependencies));

        FailureOutcome outcome;
        const auto started_at = std::chrono::steady_clock::now();
        boost::asio::co_spawn(
            loop.ioc(),
            [&]() -> boost::asio::awaitable<void> {
                const auto deadline = std::chrono::steady_clock::now() + 15s;
                while (std::chrono::steady_clock::now() < deadline) {
                    if (autopilot->state() == types::SwarmState::Ready) {
                        outcome.reached_ready = true;
                    }
                    const auto rpc_state = engine.status().rpc_state;
                    const bool engine_stopped =
                        rpc_state == types::RpcState::Absent || rpc_state == types::RpcState::Stopped;
                    if (autopilot->state() == types::SwarmState::Idle && autopilot->last_error_code().has_value() &&
                        engine_stopped) {
                        outcome.error_code = autopilot->last_error_code();
                        outcome.total_elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - started_at);
                        loop.stop();
                        co_return;
                    }
                    boost::asio::steady_timer timer{loop.ioc()};
                    timer.expires_after(10ms);
                    co_await timer.async_wait(boost::asio::use_awaitable);
                }
                outcome.timed_out = true;
                loop.stop();
            },
            boost::asio::detached);

        boost::asio::post(loop.ioc(), [&autopilot] { autopilot->on_start(); });
        loop.run();

        EXPECT_FALSE(outcome.timed_out);
        EXPECT_FALSE(outcome.reached_ready);
        EXPECT_TRUE(outcome.error_code.has_value());
        EXPECT_EQ(outcome.error_code.value_or(types::ErrorCode::ProtocolError), types::ErrorCode::PlacementMismatch);
        EXPECT_EQ(autopilot->state(), types::SwarmState::Idle);
        EXPECT_FALSE(autopilot->actual_tok_s().has_value());
        EXPECT_EQ(registry.model_state(), types::ModelState::NotStarted);
        const auto rpc_state = engine.status().rpc_state;
        EXPECT_TRUE(rpc_state == types::RpcState::Absent || rpc_state == types::RpcState::Stopped);
        autopilot.reset();
        return outcome;
    }
};

TEST_F(AutopilotPlacementFailureTest, MissingDiagnosticsFailsVerifyWithoutReady) {
    expect_placement_failure({"--placement-mode", "none"});
}

TEST_F(AutopilotPlacementFailureTest, UnknownPlacementDeviceFailsVerifyWithoutReady) {
    expect_placement_failure({"--placement-mode", "unknown_device", "--placement-layers", "2"});
}

TEST_F(AutopilotPlacementFailureTest, IncompletePlacementDiagnosticsFailsVerifyWithoutReady) {
    expect_placement_failure({"--placement-mode", "incomplete", "--placement-layers", "2"});
}

TEST_F(AutopilotPlacementFailureTest, WrongEndpointFailsVerifyWithoutReady) {
    expect_placement_failure({"--placement-mode", "wrong_endpoint", "--placement-layers", "2"});
}

TEST_F(AutopilotPlacementFailureTest, DeploymentIdMismatchFailsVerifyWithoutReady) {
    expect_placement_failure({"--placement-layers", "2"}, 600ms, true);
}

TEST_F(AutopilotPlacementFailureTest, ParseErrorDiagnosticsFailsFast) {
    const auto outcome =
        expect_placement_failure({"--placement-mode", "parse_error", "--placement-layers", "2"}, 5000ms);
    EXPECT_LT(outcome.total_elapsed, 3500ms);
}

class AutopilotMultiNodeTest : public ::testing::Test {
   protected:
    void SetUp() override {
        try {
            const auto metrics = process::Cgroup::current().read_metrics();
            if (!metrics.limits.memory_max.has_value()) {
                GTEST_SKIP() << "A finite cgroup memory.max is required for deployment phases";
            }
            process::Cgroup::current().reset_memory_peak();
        } catch (const process::CgroupUnavailable& error) {
            GTEST_SKIP() << "A writable cgroup is required for deployment phases: " << error.what();
        }
    }

    struct Outcome {
        bool timed_out = false;
        bool reached_ready = false;
        bool shutdown_called = false;
        bool engine_stopped = false;
        bool rpc_stopped_published = false;
        std::optional<types::ErrorCode> error_code;
        types::DeploymentId deployment_id = 0;
        std::optional<LayerRange> initiator_range;
        std::optional<LayerRange> n2_range;
        std::optional<LayerRange> n3_range;
        std::optional<double> initiator_share;
        std::optional<double> n2_share;
        std::optional<double> n3_share;
    };

    Outcome run_multi_node(const std::vector<std::string>& scenario_args,
                           std::chrono::milliseconds verify_timeout = 3000ms, bool stop_heartbeats_in_verify = false,
                           bool add_weak_neighbor = false) {
        const auto port = pick_free_port();
        std::vector<std::string> extra_args = scenario_args;
        extra_args.emplace_back("--placement-layers");
        extra_args.emplace_back("3");
        if (add_weak_neighbor) {
            extra_args.emplace_back("--placement-extra-endpoint");
            extra_args.emplace_back("10.0.0.4:50052");
        }
        const auto wrapper = make_emulator_wrapper(port, "normal", extra_args);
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
        const auto n2 = registry.join("agent-n2", "neighbor-2", NodeRole::Neighbor,
                                      MemoryBudget{8ULL * 1024 * 1024 * 1024, 8ULL * 1024 * 1024 * 1024},
                                      NodeCaps{8, 20'000'000'000ULL}, "10.0.0.2");
        const auto n3 = registry.join("agent-n3", "neighbor-3", NodeRole::Neighbor,
                                      MemoryBudget{8ULL * 1024 * 1024 * 1024, 8ULL * 1024 * 1024 * 1024},
                                      NodeCaps{8, 20'000'000'000ULL}, "10.0.0.3");
        if (add_weak_neighbor) {
            registry.join("agent-n4", "neighbor-weak", NodeRole::Neighbor, MemoryBudget{1024, 1024}, NodeCaps{1, 1},
                          "10.0.0.4");
        }
        engine::Engine engine{loop, wrapper};
        autopilot::EnginePlacementProbe placement_probe{engine, registry};
        dispatcher::ChatDispatcher dispatcher{engine};

        auto config = make_config(port);
        config.model_path = std::filesystem::path(TEST_DATA_DIR) / "gguf" / "with_pinned.gguf";
        config.engine_executable = wrapper;
        config.timeouts.verify = verify_timeout;
        Autopilot::Dependencies dependencies;
        dependencies.loop = &loop;
        dependencies.registry = &registry;
        dependencies.engine = &engine;
        dependencies.dispatcher = &dispatcher;
        dependencies.timers = &timers;
        dependencies.placement_probe = [&placement_probe] { return placement_probe.probe(); };
        dependencies.placement_probe_status = [&placement_probe] { return placement_probe.probe_status(); };
        dependencies.placement_probe_failure_reason = [&placement_probe] { return placement_probe.failure_reason(); };
        Outcome outcome;
        dependencies.on_shutdown = [&outcome, &loop] {
            outcome.shutdown_called = true;
            loop.stop();
        };
        autopilot = std::make_unique<Autopilot>(std::move(config), std::move(dependencies));

        std::map<std::string, std::uint64_t> heartbeat_seq{{n2.node_id, 0}, {n3.node_id, 0}};
        bool heartbeats_stopped = false;
        boost::asio::co_spawn(
            loop.ioc(),
            [&]() -> boost::asio::awaitable<void> {
                while (true) {
                    if (stop_heartbeats_in_verify && autopilot != nullptr &&
                        autopilot->state() == types::SwarmState::Deploying &&
                        autopilot->phase() == types::DeployPhase::Verify) {
                        heartbeats_stopped = true;
                    }
                    if (!heartbeats_stopped) {
                        for (const auto& node_id : {n2.node_id, n3.node_id}) {
                            const auto record = registry.find(node_id);
                            if (!record.has_value()) {
                                continue;
                            }
                            const auto desired = record->desired;
                            ObservedState observed;
                            observed.seq = ++heartbeat_seq[node_id];
                            observed.deployment_id = desired.deployment_id;
                            if (desired.action == types::Action::Measure) {
                                observed.measurements.cpu_score = 1.0;
                                observed.measurements.available_bytes = record->memory_limit_bytes;
                                observed.measurements.mem_bw_Bps = record->caps.memory_bandwidth_bps;
                            }
                            if (desired.action == types::Action::RpcRunning && desired.deployment_id != kNoDeployment) {
                                observed.rpc_state = types::RpcState::Running;
                                observed.memory_deployment_id = desired.deployment_id;
                                observed.memory_current_bytes = 1024U;
                                observed.memory_limit_bytes = 1'000'000U;
                                observed.memory_peak_bytes = 2048U;
                            } else if (desired.action == types::Action::Disband ||
                                       desired.action == types::Action::RpcStopped) {
                                observed.rpc_state = types::RpcState::Stopped;
                                observed.memory_deployment_id = desired.deployment_id;
                                observed.memory_current_bytes = 1024U;
                                observed.memory_limit_bytes = 1'000'000U;
                                observed.memory_peak_bytes = 2048U;
                            } else {
                                observed.rpc_state = types::RpcState::Stopped;
                            }
                            static_cast<void>(registry.observe(node_id, observed));
                            if (desired.action == types::Action::Disband) {
                                registry.confirm_disband(node_id, desired.deployment_id, observed.seq);
                            }
                        }
                    }
                    boost::asio::steady_timer timer{loop.ioc()};
                    timer.expires_after(15ms);
                    boost::system::error_code error;
                    co_await timer.async_wait(boost::asio::redirect_error(boost::asio::use_awaitable, error));
                    if (error) {
                        co_return;
                    }
                }
            },
            boost::asio::detached);

        boost::asio::co_spawn(
            loop.ioc(),
            [&]() -> boost::asio::awaitable<void> {
                const auto deadline = std::chrono::steady_clock::now() + 20s;
                while (std::chrono::steady_clock::now() < deadline) {
                    if (autopilot->state() == types::SwarmState::Ready && !outcome.reached_ready) {
                        outcome.reached_ready = true;
                        outcome.deployment_id = autopilot->deployment_id();
                        const auto snapshot = registry.snapshot();
                        const auto capture = [&](const std::string& node_id, std::optional<LayerRange>& range,
                                                 std::optional<double>& share) {
                            const auto it = std::ranges::find_if(
                                snapshot, [&node_id](const NodeRecord& record) { return record.node_id == node_id; });
                            if (it != snapshot.end() && it->verified_layers.has_value() &&
                                it->verified_layers->deployment_id == outcome.deployment_id) {
                                range = it->verified_layers->range;
                            }
                            share = registry.work_share(node_id, 3U);
                        };
                        capture(initiator.node_id, outcome.initiator_range, outcome.initiator_share);
                        capture(n2.node_id, outcome.n2_range, outcome.n2_share);
                        capture(n3.node_id, outcome.n3_range, outcome.n3_share);
                        autopilot->on_disband();
                    }
                    const auto rpc_state = engine.status().rpc_state;
                    const bool engine_stopped =
                        rpc_state == types::RpcState::Absent || rpc_state == types::RpcState::Stopped;
                    if (outcome.shutdown_called) {
                        outcome.engine_stopped = engine_stopped;
                        loop.stop();
                        co_return;
                    }
                    if (autopilot->state() == types::SwarmState::Idle && autopilot->last_error_code().has_value() &&
                        engine_stopped) {
                        const auto r2 = registry.find(n2.node_id);
                        const auto r3 = registry.find(n3.node_id);
                        const bool stopped_published = r2.has_value() && r3.has_value() &&
                                                       r2->desired.action == types::Action::RpcStopped &&
                                                       r3->desired.action == types::Action::RpcStopped;
                        if (stopped_published) {
                            outcome.error_code = autopilot->last_error_code();
                            outcome.engine_stopped = true;
                            outcome.rpc_stopped_published = true;
                            loop.stop();
                            co_return;
                        }
                    }
                    boost::asio::steady_timer timer{loop.ioc()};
                    timer.expires_after(10ms);
                    co_await timer.async_wait(boost::asio::use_awaitable);
                }
                outcome.timed_out = true;
                loop.stop();
            },
            boost::asio::detached);

        boost::asio::post(loop.ioc(), [&autopilot] { autopilot->on_start(); });
        loop.run();
        const auto final_rpc_state = engine.status().rpc_state;
        outcome.engine_stopped =
            final_rpc_state == types::RpcState::Absent || final_rpc_state == types::RpcState::Stopped;
        autopilot.reset();
        return outcome;
    }
};

TEST_F(AutopilotMultiNodeTest, RpcDeploymentVerifiedAndReady) {
    const auto outcome = run_multi_node({});
    EXPECT_FALSE(outcome.timed_out);
    EXPECT_TRUE(outcome.reached_ready);
    EXPECT_FALSE(outcome.error_code.has_value());
    EXPECT_TRUE(outcome.shutdown_called);
    EXPECT_TRUE(outcome.engine_stopped);
    EXPECT_EQ(outcome.deployment_id, 1U);
    ASSERT_TRUE(outcome.initiator_range.has_value());
    ASSERT_TRUE(outcome.n2_range.has_value());
    ASSERT_TRUE(outcome.n3_range.has_value());
    EXPECT_EQ(*outcome.initiator_range, (LayerRange{0U, 1U}));
    EXPECT_EQ(*outcome.n2_range, (LayerRange{1U, 2U}));
    EXPECT_EQ(*outcome.n3_range, (LayerRange{2U, 3U}));
    ASSERT_TRUE(outcome.initiator_share.has_value());
    ASSERT_TRUE(outcome.n2_share.has_value());
    ASSERT_TRUE(outcome.n3_share.has_value());
    EXPECT_NEAR(*outcome.initiator_share, 1.0 / 3.0, 1e-12);
    EXPECT_NEAR(*outcome.n2_share, 1.0 / 3.0, 1e-12);
    EXPECT_NEAR(*outcome.n3_share, 1.0 / 3.0, 1e-12);
}

TEST_F(AutopilotMultiNodeTest, RangeMismatchFailsVerify) {
    const auto outcome = run_multi_node({"--placement-mode", "range_mismatch"});
    EXPECT_FALSE(outcome.timed_out);
    EXPECT_FALSE(outcome.reached_ready);
    ASSERT_TRUE(outcome.error_code.has_value());
    EXPECT_EQ(*outcome.error_code, types::ErrorCode::PlacementMismatch);
    EXPECT_TRUE(outcome.engine_stopped);
    EXPECT_TRUE(outcome.rpc_stopped_published);
}

TEST_F(AutopilotMultiNodeTest, OutputLayerMismatchFailsVerify) {
    const auto outcome = run_multi_node({"--placement-mode", "output_mismatch"});
    EXPECT_FALSE(outcome.timed_out);
    EXPECT_FALSE(outcome.reached_ready);
    ASSERT_TRUE(outcome.error_code.has_value());
    EXPECT_EQ(*outcome.error_code, types::ErrorCode::PlacementMismatch);
    EXPECT_TRUE(outcome.engine_stopped);
    EXPECT_TRUE(outcome.rpc_stopped_published);
}

TEST_F(AutopilotMultiNodeTest, WrongEndpointFailsVerify) {
    const auto outcome = run_multi_node({"--placement-mode", "wrong_endpoint"});
    EXPECT_FALSE(outcome.timed_out);
    EXPECT_FALSE(outcome.reached_ready);
    ASSERT_TRUE(outcome.error_code.has_value());
    EXPECT_EQ(*outcome.error_code, types::ErrorCode::PlacementMismatch);
    EXPECT_TRUE(outcome.engine_stopped);
    EXPECT_TRUE(outcome.rpc_stopped_published);
}

TEST_F(AutopilotMultiNodeTest, MissingNodeFailsVerify) {
    const auto outcome = run_multi_node({"--placement-mode", "missing_node"});
    EXPECT_FALSE(outcome.timed_out);
    EXPECT_FALSE(outcome.reached_ready);
    ASSERT_TRUE(outcome.error_code.has_value());
    EXPECT_EQ(*outcome.error_code, types::ErrorCode::PlacementMismatch);
    EXPECT_TRUE(outcome.engine_stopped);
    EXPECT_TRUE(outcome.rpc_stopped_published);
}

TEST_F(AutopilotMultiNodeTest, ExtraNodeFailsVerify) {
    const auto outcome = run_multi_node({"--placement-mode", "extra_node"}, 3000ms, false, true);
    EXPECT_FALSE(outcome.timed_out);
    EXPECT_FALSE(outcome.reached_ready);
    ASSERT_TRUE(outcome.error_code.has_value());
    EXPECT_EQ(*outcome.error_code, types::ErrorCode::PlacementMismatch);
    EXPECT_TRUE(outcome.engine_stopped);
    EXPECT_TRUE(outcome.rpc_stopped_published);
}

TEST_F(AutopilotMultiNodeTest, StaleNeighborHeartbeatAfterGenerationFailsVerify) {
    const auto outcome = run_multi_node({}, 1200ms, true);
    EXPECT_FALSE(outcome.timed_out);
    EXPECT_FALSE(outcome.reached_ready);
    ASSERT_TRUE(outcome.error_code.has_value());
    EXPECT_EQ(*outcome.error_code, types::ErrorCode::CgroupUnavailable);
    EXPECT_TRUE(outcome.engine_stopped);
    EXPECT_TRUE(outcome.rpc_stopped_published);
}

}  // namespace
}  // namespace swarm::initiator::autopilot
