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
#include <charconv>
#include <cstdlib>
#include <iostream>
#include <nlohmann/json.hpp>
#include <stdexcept>

#include "create_options.hpp"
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
                    nlohmann::json reply{
                        {"swarm_id", registry.swarm_id()},
                        {"node_id", rec.node_id},
                        {"heartbeat_interval_ms", 1000},
                        {"node_timeout_ms", 3000},
                        {"model_state", std::string{types::to_string(registry.model_state())}},
                    };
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
                req->reply(std::move(resp));
                return;
            }
            const auto node_id = body.value("node_id", "");
            if (node_id.empty()) {
                resp.status = 400;
                resp.body = R"({"error":{"code":"missing_node_id"}})";
                req->reply(std::move(resp));
                return;
            }
            const auto existing = registry.find(node_id);
            if (!existing.has_value()) {
                resp.status = 404;
                resp.body = R"({"error":{"code":"unknown_node"}})";
                req->reply(std::move(resp));
                return;
            }

            // Start from the previous observed state so measurements / port are
            // preserved when the heartbeat body omits them.
            ObservedState observed = existing->observed;

            if (body.contains("rpc") && body["rpc"].is_object()) {
                const auto& rpc = body["rpc"];
                if (rpc.contains("state")) {
                    const auto text = rpc["state"].get<std::string>();
                    if (const auto parsed = types::parse_rpc_state(text); parsed.has_value()) {
                        observed.rpc_state = *parsed;
                    }
                }
                if (rpc.contains("deployment_id")) {
                    // deployment_id may be number or string; normalize
                    if (rpc["deployment_id"].is_number()) {
                        observed.deployment_id = rpc["deployment_id"].get<std::uint64_t>();
                    } else if (rpc["deployment_id"].is_string()) {
                        const auto text = rpc["deployment_id"].get<std::string>();
                        std::uint64_t id = 0;
                        const auto* first = text.data();
                        const auto* last = first + text.size();
                        const auto result = std::from_chars(first, last, id);
                        if (result.ec == std::errc{} && result.ptr == last) {
                            observed.deployment_id = id;
                        }
                    }
                }
                if (rpc.contains("port") && rpc["port"].is_number()) {
                    observed.rpc_port = static_cast<std::uint16_t>(rpc["port"].get<unsigned>());
                }
            }

            const auto result = registry.observe(node_id, observed);
            if (result == ObserveResult::VersionMismatch) {
                // TODO: emit a log / let autopilot trigger rebuild in a follow-up.
            }

            // Re-fetch after observe() — state may have changed (Idle <-> Assigned).
            // §6.1: node_state in heartbeat-reply is the initiator's DESIRED state.
            // Until autopilot exists, echo the current observed state so the neighbour
            // has feedback about how the initiator sees it.
            const auto updated = registry.find(node_id);
            nlohmann::json reply{{"node_state", std::string{types::to_string(updated->state)}},
                                 {"model_state", std::string{types::to_string(registry.model_state())}},
                                 {"commands", nlohmann::json::array()}};

            resp.body = reply.dump();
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
    (void)options;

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
