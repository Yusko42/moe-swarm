#include <boost/asio/co_spawn.hpp>
#include <boost/asio/ip/host_name.hpp>
#include <boost/asio/ip/udp.hpp>
#include <boost/asio/signal_set.hpp>
#include <boost/asio/thread_pool.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <utility>

#include "agent/agent.hpp"
#include "auth/sha256.hpp"
#include "console/console.hpp"
#include "join_options.hpp"
#include "measure/measure.hpp"
#include "process/runtime_paths.hpp"

namespace swarm::neighbor {
namespace {
namespace asio = boost::asio;
namespace fs = std::filesystem;

std::string digest(const fs::path& path) { return auth::sha256_hex(auth::sha256_file(path)); }

agent::AgentConfig make_config(asio::io_context& io, const JoinOptions& options) {
    agent::AgentConfig config;
    config.initiator = {options.ip, options.port};
    // UDP connect selects the local address for the route without sending a packet.
    asio::ip::udp::socket route{io, asio::ip::udp::v4()};
    route.connect({asio::ip::make_address_v4(options.ip), options.port});
    config.rpc_listen = {route.local_endpoint().address().to_string(), 50052};

    const auto bin = fs::read_symlink("/proc/self/exe").parent_path();
    const auto* override_dir = std::getenv("SWARM_RPC_DIR");
    const auto resolve = [&](const char* name) {
        return override_dir && *override_dir ? fs::absolute(override_dir) / name : process::llama_tool(bin, name);
    };
    config.rpc_executable = resolve("ggml-rpc-server");
    if (!fs::exists(config.rpc_executable)) {
        const auto legacy = resolve("rpc-server");
        if (fs::exists(legacy)) config.rpc_executable = legacy;
    }
    const auto dir = config.rpc_executable.parent_path();
    config.cpu_backend_directory = dir;
    config.log_file = fs::absolute("neighbor.jsonl");
    config.rpc_output = fs::absolute("neighbor-rpc.log");

    // Temporary snapshot of the local build until a reference manifest is available.
    auto& registration = config.registration;
    registration.binary_sha256 = digest(config.rpc_executable);
    for (const auto& entry : fs::directory_iterator(dir)) {
        const auto name = entry.path().filename().string();
        if (name.starts_with("libggml-cpu-") && name.ends_with(".so") && entry.is_regular_file()) {
            config.cpu_backend_sha256.emplace(name, digest(entry.path()));
        }
    }
    if (config.cpu_backend_sha256.empty()) {
        throw std::runtime_error("Нет libggml-cpu-*.so в " + dir.string() +
                                 ". Укажите SWARM_RPC_DIR с rpc-server и CPU-библиотеками");
    }
    registration.node_hw_id = digest(fs::exists("/etc/machine-id") ? "/etc/machine-id" : "/etc/hostname");
    registration.hostname = asio::ip::host_name();
    // Pinned external/llama submodule revision and RPC_PROTO_MAJOR_VERSION.
    registration.engine_commit = "cd959bae99ff4bed22bef2604f45241c09bbb8c8";
    registration.ggml_rpc_version = 8;
    registration.ram_bytes = options.memory_gib * types::kGib;
    registration.mem_available_bytes = measure::MemoryMeasure::host_memory().mem_available_bytes;
    return config;
}

class Actions final : public NeighborConsoleActions {
   public:
    explicit Actions(const JoinOptions& options) : options_(options) {}
    std::optional<agent::Agent> node;

    NeighborConsoleStatus status() const override {
        const auto state = node->observed();
        NeighborConsoleStatus result;
        result.swarm_address = options_.ip + ":" + std::to_string(options_.port);
        result.provided_bytes = options_.memory_gib * types::kGib;
        result.state = state.node_state;
        result.used_bytes = state.memory_current;
        if (state.loading_memory) {
            result.weights_bytes = state.loading_memory->layers.weights_bytes;
            result.kv_bytes = state.loading_memory->layers.kv_bytes;
            result.base_bytes = state.loading_memory->base_bytes;
        }
        if (state.rpc_state == types::RpcState::Loading || state.rpc_state == types::RpcState::Starting) {
            result.model_state = types::ModelState::Placing;
        } else if (state.rpc_state == types::RpcState::Running && state.measurements.progress_pct == 100) {
            result.model_state = types::ModelState::Ready;
        }
        return result;
    }

    void request_leave(bool force) override { node->request_leave(force); }

   private:
    const JoinOptions& options_;
};

asio::awaitable<agent::Measurements> measure_node(std::stop_token stop) {
    const auto cpu = measure::CpuMeasure::run(measure::kNodeCpuOptions, stop);
    if (!cpu) throw std::runtime_error("Замер CPU отменён");
    agent::Measurements result;
    result.cpu_score = cpu->cpu_score;
    result.mem_bw_Bps = cpu->mem_bw_Bps;
    result.available_bytes = measure::MemoryMeasure{}.read().available_bytes();
    co_return result;
}

int run_session(asio::io_context& io, const JoinOptions& options, agent::AgentConfig config) {
    bool connected = false;
    auto exit_reason = agent::ExitReason::Stopped;
    Actions actions{options};
    NeighborConsole console{io, actions, std::cout};
    agent::AgentCallbacks callbacks;
    asio::thread_pool worker{1};
    callbacks.measure = [&worker](std::stop_token stop) -> asio::awaitable<agent::Measurements> {
        co_return co_await asio::co_spawn(worker, measure_node(stop), asio::use_awaitable);
    };
    callbacks.on_observed = [&](const agent::Observed& state) {
        if (!connected && state.session && state.node_state != types::NodeState::Left) {
            connected = true;
            console.notify(NeighborConsoleNotice::Connected);
        }
    };
    callbacks.on_exit = [&](agent::ExitReason reason) {
        exit_reason = reason;
        io.stop();
    };
    actions.node.emplace(io, std::move(config), std::move(callbacks));
    asio::signal_set signals{io, SIGINT, SIGTERM};
    signals.async_wait([&](const boost::system::error_code& error, int) {
        if (!error) actions.node->request_leave(true);
    });
    console.start();
    actions.node->start();
    io.run();

    if (exit_reason == agent::ExitReason::Left || exit_reason == agent::ExitReason::Disbanded) {
        console.notify(exit_reason == agent::ExitReason::Left ? NeighborConsoleNotice::Left
                                                              : NeighborConsoleNotice::Disbanded);
        return EXIT_SUCCESS;
    }
    if (const auto error = actions.node->observed().last_error) {
        if (exit_reason == agent::ExitReason::RegistrationFailed) {
            std::cerr << "Не удалось зарегистрироваться в рое: " << types::to_string(*error) << '\n';
            return EXIT_FAILURE;
        }
        std::cerr << "Сосед: " << types::to_string(*error) << '\n';
    }
    console.notify(connected ? NeighborConsoleNotice::ConnectionLost : NeighborConsoleNotice::ConnectionFailed);
    return EXIT_FAILURE;
}
}  // namespace

int run_join_runtime(const JoinOptions& options) {
    asio::io_context io;
    auto config = make_config(io, options);
    const auto cpu = measure::CpuMeasure::run(measure::kNodeCpuOptions);
    if (!cpu) throw std::runtime_error("Замер CPU отменён");
    config.registration.cores = cpu->cpu.logical_cpus;
    config.registration.flags = cpu->cpu.flags;
    config.registration.mem_bw_Bps = cpu->mem_bw_Bps;

    return run_session(io, options, std::move(config));
}
}  // namespace swarm::neighbor
