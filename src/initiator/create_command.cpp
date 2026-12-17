#include "create_command.hpp"

#include "http/http_application.hpp"
#include "http/http_server.hpp"
#include "http/registry_backend.hpp"
#include "http/static_files.hpp"
#include "http/stubs.hpp"
#include "loop/event_loop.hpp"
#include "registry/node_registry.hpp"

#ifdef _WIN32
#include <windows.h>
#else
#include <fstream>
#include <sstream>
#endif

#include <CLI/CLI.hpp>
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
    const auto result = validate_create_options({args.model, args.memory, args.port}, available_ram_bytes());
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

    swarm::initiator::NodeRegistry registry;
    auto bound_address = std::make_shared<std::string>();
    auto dependencies = swarm::initiator::http::make_default_dependencies();
    dependencies.agent = std::make_shared<swarm::initiator::http::RegistryAgentBackend>(registry);
    dependencies.state = std::make_shared<swarm::initiator::http::RegistryStateProvider>(
        registry, [bound_address] { return *bound_address; });
    EventLoop loop{swarm::initiator::http::make_event_dispatcher(std::move(dependencies))};
    swarm::initiator::http::HttpServer server{loop, options.port, swarm::initiator::http::default_ui_options()};
    if (!server.bind()) {
        std::cerr << "Порт " << options.port << " занят. Укажите другой параметром --port\n";
        return EXIT_FAILURE;
    }
    *bound_address = server.address();
    std::cout << "Рой создан. Адрес: " << server.address() << std::endl;
    loop.run();

    return EXIT_SUCCESS;
}

}  // namespace swarm::initiator
