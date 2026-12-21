#include "create_command.hpp"

#include "autopilot/autopilot.hpp"
#include "autopilot/engine_placement_probe.hpp"
#include "console/console.hpp"
#include "console/messages.hpp"
#include "engine/engine.hpp"
#include "http/chat_protocol.hpp"
#include "http/dispatcher_backend.hpp"
#include "http/http_application.hpp"
#include "http/http_server.hpp"
#include "http/registry_backend.hpp"
#include "http/static_files.hpp"
#include "loop/event_loop.hpp"
#include "loop/timer_service.hpp"
#include "measure/measure.hpp"
#include "model_profile/model_profile.hpp"
#include "registry/node_registry.hpp"

#ifdef _WIN32
#include <windows.h>
#else
#include <boost/asio/signal_set.hpp>
#include <csignal>
#include <fstream>
#include <sstream>
#endif

#include <CLI/CLI.hpp>
#include <boost/asio/ip/host_name.hpp>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <functional>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <utility>

#include "create_options.hpp"
#include "process/memory_scope.hpp"
#include "process/runtime_paths.hpp"
#include "types/types.hpp"

namespace swarm::initiator {
namespace {

constexpr auto kDispatcherTickInterval = std::chrono::milliseconds{100};
constexpr auto kNodeLivenessPollInterval = std::chrono::milliseconds{500};

std::uint64_t available_ram_bytes() {
#ifdef _WIN32
    MEMORYSTATUSEX memory{};
    memory.dwLength = sizeof(memory);
    if (GlobalMemoryStatusEx(&memory) != 0) {
        return memory.ullAvailPhys;
    }
#else
    std::ifstream meminfo{"/proc/meminfo"};
    std::string line{};
    while (std::getline(meminfo, line)) {
        if (!line.starts_with("MemAvailable:")) {
            continue;
        }

        std::istringstream field{line};
        std::string name{};
        std::uint64_t kib = 0;
        if (field >> name >> kib) {
            return kib * 1024;
        }
        break;
    }
#endif
    throw std::runtime_error("Не удалось определить объём доступной оперативной памяти");
}

int run_initiator(const CreateOptions& options, std::uint64_t available) {
    // Components need the loop at construction. The final dispatcher is
    // installed below before any event source is started or the loop runs.
    EventLoop::Dispatcher dispatch;
    EventLoop loop{[&dispatch](const Event& event) { dispatch(event); }};
    NodeRegistry registry;
    NodeCaps local_caps;
    if (const auto cpu = measure::CpuMeasure::run(measure::kNodeCpuOptions)) {
        local_caps.cores = cpu->cpu.logical_cpus;
        local_caps.memory_bandwidth_bps = cpu->mem_bw_Bps;
    }
    registry.register_initiator("initiator", boost::asio::ip::host_name(),
                                {.limit_bytes = options.memory_gib * types::kGib, .available_bytes = available},
                                local_caps);
    TimerService timers{loop};
    autopilot::AutopilotConfig config;
    config.model_path = options.model_path;
#ifdef __linux__
    const auto bin = std::filesystem::read_symlink("/proc/self/exe").parent_path();
    config.engine_executable = process::llama_tool(bin, "llama-server");
#endif
    engine::Engine engine{loop, config.engine_executable};
    autopilot::EnginePlacementProbe placement_probe{engine, registry};
    dispatcher::ChatDispatcher chat{engine};
    autopilot::Autopilot pilot{
        std::move(config),
        {.loop = &loop,
         .registry = &registry,
         .dispatcher = &chat,
         .engine = &engine,
         .timers = &timers,
         .on_console_message = [](std::string_view message) { console::write_message(std::cout, message); },
         .placement_probe = [&placement_probe] { return placement_probe.probe(); },
         .on_shutdown = [&loop] { loop.stop(); },
         .placement_probe_status = [&placement_probe] { return placement_probe.probe_status(); },
         .placement_probe_failure_reason = [&placement_probe] { return placement_probe.failure_reason(); }}};
    http::HttpServer server{loop, options.port, http::default_ui_options()};
    if (!server.bind()) {
        std::cerr << "Порт " << options.port << " занят. Укажите другой параметром --port\n";
        return EXIT_FAILURE;
    }

    std::uint32_t total_layers = 0;
    try {
        const auto profile = build_profile(read_gguf_header(options.model_path));
        total_layers = static_cast<std::uint32_t>(profile.layers.size());
    } catch (const std::runtime_error&) {
        // Model validation belongs to deployment. Leave the share unknown until a profile is available.
        total_layers = 0;
    }

    auto chat_backend = std::make_shared<http::DispatcherChatBackend>(chat);
    http::HttpDependencies dependencies;
    dependencies.chat = chat_backend;
    dependencies.context = std::make_shared<http::EngineContextEstimator>(engine);

    auto agent = std::make_shared<http::RegistryAgentBackend>(
        registry,
        [&](const NodeRecord& node, std::string_view replaced_id) {
            const auto memory_gb = static_cast<double>(node.memory_limit_bytes) / types::kGib;
            console::write_message(std::cout, console::messages::joined(node.name, memory_gb));
            // The replacement is already in the registry. A single loss event invalidates
            // the old assignment and includes the new session when rebuilding the plan.
            if (replaced_id.empty()) {
                pilot.on_node_joined(node.node_id);
            } else {
                pilot.on_node_lost(replaced_id);
            }
        },
        [&](const NodeRecord& node) {
            timers.schedule(std::chrono::milliseconds{http::kDefaultLossTimeoutMs}, LeaveTimeout{node.node_id});
        });
    dependencies.agent = agent;

    auto state = std::make_shared<http::RegistryStateProvider>(
        registry, [&server] { return server.address(); }, dependencies.chat.get(), total_layers,
        [&pilot] {
            http::DeploymentSnapshot snapshot;
            snapshot.state = std::string{types::to_string(pilot.state())};
            if (pilot.state() == types::SwarmState::Deploying) {
                snapshot.phase = std::string{types::to_string(pilot.phase())};
            }
            snapshot.actual_tok_s = pilot.actual_tok_s();
            return snapshot;
        });
    dependencies.state = state;

    auto handle_http = http::make_event_dispatcher(std::move(dependencies));
    dispatch = [&](const Event& event) {
        if (const auto* command = std::get_if<ConsoleCommand>(&event)) {
            console::handle_command(*command, pilot, *state, std::cout);
        } else if (std::holds_alternative<ShutdownRequested>(event)) {
            if (pilot.state() != types::SwarmState::Disbanding) {
                loop.stop();
            }
        } else if (const auto* join = std::get_if<HttpAgentJoinRequest>(&event);
                   join && pilot.state() == types::SwarmState::Disbanding) {
            join->reply(http::make_error_response(409, "disbanded"));
        } else if (const auto* timeout = std::get_if<LeaveTimeout>(&event)) {
            if (const auto name = agent->complete_leave(timeout->node_id, std::chrono::steady_clock::now())) {
                pilot.on_node_left(timeout->node_id);
                console::write_message(std::cout, console::messages::left(*name));
                console::print_nodes(std::cout, state->snapshot());
            } else if (pilot.state() != types::SwarmState::Disbanding && agent->is_leave_allowed(timeout->node_id)) {
                timers.schedule(std::chrono::milliseconds{http::kDefaultHeartbeatMs}, LeaveTimeout{timeout->node_id});
            }
        } else if (const auto* timer = std::get_if<TimerExpired>(&event)) {
            pilot.on_timer(timer->timer_id, timer->deployment_id);
        } else if (const auto* exited = std::get_if<ProcessExited>(&event)) {
            // Ignore stale notifications from an older engine instance.
            const auto status = engine.status();
            const auto deployment_matches = exited->deployment_id == 0 || status.deployment_id == exited->deployment_id;
            if (deployment_matches && status.rpc_state == types::RpcState::Failed) {
                const auto deployment_id = exited->deployment_id != 0 ? exited->deployment_id : status.deployment_id;
                const auto code =
                    status.last_error.has_value() ? engine::to_error_code(*status.last_error) : exited->error_code;
                pilot.on_engine_exited(deployment_id, code);
            }
        } else if (std::holds_alternative<NodeLivenessCheck>(event)) {
            const auto swarm_state = pilot.state();
            if (swarm_state != types::SwarmState::Disbanding && swarm_state != types::SwarmState::Failed) {
                const auto context = swarm_state == types::SwarmState::Deploying ? AvailabilityContext::Deploying
                                                                                 : AvailabilityContext::Ready;
                const auto now = std::chrono::steady_clock::now();
                std::string first_lost_node;
                for (const auto& node : registry.snapshot()) {
                    if (node.role != NodeRole::Neighbor || node.state == types::NodeState::Lost ||
                        node.state == types::NodeState::Left || agent->is_leave_allowed(node.node_id) ||
                        !registry.is_stale(node.node_id, now, context)) {
                        continue;
                    }
                    if (registry.mark_lost(node.node_id) && first_lost_node.empty()) {
                        first_lost_node = node.node_id;
                    }
                }
                if (!first_lost_node.empty()) {
                    pilot.on_node_lost(first_lost_node);
                }
                timers.schedule(kNodeLivenessPollInterval, NodeLivenessCheck{});
            }
        } else {
            handle_http(event);
        }
    };

#ifndef _WIN32
    boost::asio::signal_set signals{loop.ioc(), SIGINT, SIGTERM};
    signals.async_wait([&loop](const boost::system::error_code& error, int) {
        if (!error) {
            loop.post(ShutdownRequested{});
        }
    });
#endif

    boost::asio::steady_timer tick{loop.ioc()};
    std::function<void()> schedule_tick = [&] {
        tick.expires_after(kDispatcherTickInterval);
        tick.async_wait([&](const boost::system::error_code& error) {
            if (error) {
                return;
            }
            chat.on_tick(std::chrono::steady_clock::now());
            schedule_tick();
        });
    };
    schedule_tick();

    timers.schedule(kNodeLivenessPollInterval, NodeLivenessCheck{});
    console::ConsoleReader reader{loop};
    reader.start();
    std::cout << "Рой создан. Адрес: " << server.address() << '\n' << std::flush;
    loop.run();

    return EXIT_SUCCESS;
}

}  // namespace

CLI::App& add_create_command(CLI::App& app, CreateCliArguments& args) {
    auto& create = *app.add_subcommand("create", "Create a swarm");
    create.add_option("--model", args.model, "Path to the model file (required)")->expected(0, 1);
    create.add_option("--memory", args.memory, "RAM limit in GiB (required)")->expected(0, 1);
    create
        .add_option_function<std::string>(
            "--port", [&args](const std::string& value) { args.port = value; }, "TCP port (default: 1042)")
        ->expected(0, 1);
    return create;
}

int run_create(const CreateCliArguments& args) {
    const auto available = available_ram_bytes();
    const auto result =
        validate_create_options({.model = args.model, .memory = args.memory, .port = args.port}, available);
    if (const auto* error = std::get_if<std::string>(&result); error != nullptr) {
        std::cerr << *error << '\n';
        return EXIT_FAILURE;
    }

    const auto& options = std::get<CreateOptions>(result);
    process::ensure_memory_scope(options.memory_gib * types::kGib);
    return run_initiator(options, available);
}

}  // namespace swarm::initiator
