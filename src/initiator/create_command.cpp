#include "create_command.hpp"

#ifndef _WIN32
#include "http/http_server.hpp"
#include "loop/event_loop.hpp"
#include "registry/node_registry.hpp"
#endif

#ifdef _WIN32
#include <windows.h>
#else
#include <fstream>
#include <sstream>
#endif

#include <CLI/CLI.hpp>
#include <cstdlib>
#include <iostream>
#include <nlohmann/json.hpp>
#include <stdexcept>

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

EventLoop::Dispatcher make_dispatcher(NodeRegistry& registry) {
    return [&registry](const Event& event) {
        if (const auto* req = std::get_if<HttpJoinRequest>(&event)) {
            HttpResponse resp;
            const auto body = nlohmann::json::parse(req->body, nullptr, false);
            if (body.is_discarded() || !body.is_object()) {
                resp.status = 400;
                resp.body = R"({"error":{"code":"bad_json"}})";
            } else {
                const auto agent_instance_id = body.value("agent_instance_id", "");
                const auto name = body.value("name", "");
                const auto rpc_host = body.value("rpc_host", "");
                const auto memory = body.value("memory_limit_bytes", 0ULL);
                if (agent_instance_id.empty() || name.empty()) {
                    resp.status = 400;
                    resp.body = R"({"error":{"code":"missing_fields"}})";
                } else {
                    const auto rec = registry.join(agent_instance_id, name, memory, rpc_host);
                    const auto gib = rec.memory_limit_bytes / (1024ULL * 1024ULL * 1024ULL);
                    std::cout << "Подключился узел " << rec.name << ": " << gib << " ГБ" << std::endl;
                    nlohmann::json reply{{"swarm_id", registry.swarm_id()},
                                         {"node_id", rec.node_id},
                                         {"heartbeat_interval_ms", 1000},
                                         {"node_timeout_ms", 3000},
                                         {"model_state", "idle"}};
                    resp.body = reply.dump();
                }
            }
            req->reply(std::move(resp));
        } else if (const auto* req = std::get_if<HttpHeartbeatRequest>(&event)) {
            HttpResponse resp;
            const auto body = nlohmann::json::parse(req->body, nullptr, false);
            if (body.is_discarded() || !body.is_object()) {
                resp.status = 400;
                resp.body = R"({"error":{"code":"bad_json"}})";
            } else {
                const auto node_id = body.value("node_id", "");
                if (node_id.empty()) {
                    resp.status = 400;
                    resp.body = R"({"error":{"code":"missing_node_id"}})";
                } else if (!registry.find(node_id).has_value()) {
                    resp.status = 404;
                    resp.body = R"({"error":{"code":"unknown_node"}})";
                } else {
                    nlohmann::json reply{
                        {"node_state", "connected"}, {"model_state", "idle"}, {"commands", nlohmann::json::array()}};
                    resp.body = reply.dump();
                }
            }
            req->reply(std::move(resp));
        }
    };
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

#ifdef _WIN32
    std::cerr << "Режим create пока недоступен на Windows: HTTP-сервер инициатора реализован только для Linux\n";
    return EXIT_FAILURE;
#else
    swarm::initiator::NodeRegistry registry;
    EventLoop loop{make_dispatcher(registry)};
    HttpServer server{loop, options.port};
    if (!server.bind()) {
        std::cerr << "Порт " << options.port << " занят. Укажите другой параметром --port\n";
        return EXIT_FAILURE;
    }
    std::cout << "Рой создан. Адрес: " << server.address() << std::endl;
    loop.run();

    return EXIT_SUCCESS;
#endif
}

}  // namespace swarm::initiator
