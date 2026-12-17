#include "create_command.hpp"

#include "autopilot/autopilot.hpp"
#include "console/console.hpp"
#include "console/messages.hpp"
#include "engine/engine.hpp"
#include "http/dispatcher_backend.hpp"
#include "http/http_application.hpp"
#include "http/http_server.hpp"
#include "http/registry_backend.hpp"
#include "http/static_files.hpp"
#include "http/stubs.hpp"
#include "loop/event_loop.hpp"
#include "loop/timer_service.hpp"
#include "registry/node_registry.hpp"

#ifdef _WIN32
#include <windows.h>
#else
#include <fstream>
#include <sstream>
#endif

#include <CLI/CLI.hpp>
#include <boost/asio/ip/host_name.hpp>
#include <charconv>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <utility>

#include "create_options.hpp"
#include "process/memory_scope.hpp"
#include "types/types.hpp"

namespace swarm::initiator {
namespace {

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
    const auto result = validate_create_options({args.model, args.memory, args.port}, available);
    if (const auto* error = std::get_if<std::string>(&result); error != nullptr) {
        std::cerr << *error << '\n';
        return EXIT_FAILURE;
    }

    const auto& options = std::get<CreateOptions>(result);
    process::ensure_memory_scope(options.memory_gib * types::kGib);

#ifndef NDEBUG
    std::clog << "Файл модели: " << args.model << '\n';
    std::clog << "Память: " << options.memory_gib << " ГБ\n";
    std::clog << "Порт: " << options.port << '\n';
#endif

    // Components need the loop at construction. Install the dispatcher before run().
    EventLoop::Dispatcher dispatch;
    EventLoop loop{[&dispatch](const Event& event) { dispatch(event); }};
    NodeRegistry registry;
    registry.register_initiator("initiator", boost::asio::ip::host_name(),
                                {.limit_bytes = options.memory_gib * types::kGib, .available_bytes = available}, {});
    TimerService timers{loop};
    autopilot::AutopilotConfig config;
    config.model_path = options.model_path;
    engine::Engine engine{loop, config.engine_executable};
    dispatcher::ChatDispatcher chat{engine};
    autopilot::Autopilot pilot{std::move(config),
                               {&loop, &registry, &chat, &engine, &timers,
                                [](std::string_view message) { console::write_message(std::cout, message); }}};
    http::HttpServer server{loop, options.port, http::default_ui_options()};
    if (!server.bind()) {
        std::cerr << "Порт " << options.port << " занят. Укажите другой параметром --port\n";
        return EXIT_FAILURE;
    }
    auto dependencies = http::make_default_dependencies();
    dependencies.chat = std::make_shared<http::DispatcherChatBackend>(chat);
    std::shared_ptr<http::RegistryStateProvider> state;
    auto agent = std::make_shared<http::RegistryAgentBackend>(
        registry,
        [&](const NodeRecord& node) {
            const auto memory_gb = static_cast<double>(node.memory_limit_bytes) / types::kGib;
            console::write_message(std::cout, console::messages::joined(node.name, memory_gb));
            pilot.on_node_joined(node.node_id);
        },
        [&](const NodeRecord& node) {
            pilot.on_node_left(node.node_id);
            console::write_message(std::cout, console::messages::left(node.name));
            console::print_nodes(std::cout, state->snapshot());
        });
    dependencies.agent = agent;
    state = std::make_shared<http::RegistryStateProvider>(
        registry, [&server] { return server.address(); }, dependencies.chat.get(), agent.get());
    dependencies.state = state;
    auto handle_http = http::make_event_dispatcher(std::move(dependencies));
    dispatch = [&](const Event& event) {
        if (const auto* command = std::get_if<ConsoleCommand>(&event)) {
            console::handle_command(*command, pilot, *state, std::cout);
        } else if (std::holds_alternative<ShutdownRequested>(event)) {
            loop.stop();
        } else if (const auto* timer = std::get_if<TimerExpired>(&event)) {
            pilot.on_timer(timer->timer_id, timer->deployment_id);
        } else {
            handle_http(event);
        }
    };
    std::cout << "Рой создан. Адрес: " << server.address() << std::endl;
    console::ConsoleReader reader{loop};
    reader.start();
    loop.run();

    return EXIT_SUCCESS;
}

}  // namespace swarm::initiator
