#include <unistd.h>

#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>

#include "http/http_server.hpp"
#include "process/cgroup.hpp"
#include "process/process.hpp"
#include "types/types.hpp"

namespace {

constexpr std::uint64_t kMemoryLimit = 64ULL * 1024 * 1024;

void require_isolated_scope(const swarm::process::Cgroup& group) {
    const auto unit = group.directory().filename().string();
    const auto limits = group.read_limits();
    if (!unit.starts_with("m04b-") || !unit.ends_with(".scope") || limits.memory_max != kMemoryLimit ||
        limits.swap_max != 0 || limits.oom_group) {
        throw std::runtime_error("M-04b requires a dedicated 64 MiB scope, zero swap and memory.oom.group=0");
    }
    std::ifstream processes(group.directory() / "cgroup.procs");
    pid_t pid{};
    if (!(processes >> pid) || pid != getpid() || (processes >> pid) || !processes.eof()) {
        throw std::runtime_error("M-04b requires the node to be the only process before engine startup");
    }
}

void expect_command(std::string_view expected) {
    std::string command;
    if (!std::getline(std::cin, command) || command != expected) {
        throw std::runtime_error("Expected test command: " + std::string(expected));
    }
}

void run_engine(const swarm::process::Cgroup& group, const std::string& executable) {
    require_isolated_scope(group);
    const auto before = group.read_metrics().memory_events;
    auto engine = swarm::process::ChildProcess::spawn(swarm::process::Role::Engine, executable);
    const auto status = engine.wait();
    const auto after = group.read_metrics();
    const auto oom = after.memory_events.at("oom");
    const auto kills = after.memory_events.at("oom_kill");
    if (!status || status->kind != swarm::process::ExitStatus::Kind::Signaled || status->value != SIGKILL) {
        throw std::runtime_error("Engine did not exit on SIGKILL");
    }
    if (oom <= before.at("oom") || kills != before.at("oom_kill") + 1 || after.memory_peak == 0) {
        throw std::runtime_error("Expected one OOM kill in the node's cgroup");
    }
    std::cout << swarm::types::to_string(swarm::types::ErrorCode::EngineOom) << ' ' << engine.pid() << ' '
              << status->value << ' ' << before.at("oom") << ' ' << oom << ' ' << before.at("oom_kill") << ' ' << kills
              << ' ' << after.memory_peak << std::endl;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc != 2) {
        std::cerr << "Usage: m04b-node ENGINE\n";
        return EXIT_FAILURE;
    }
    try {
        const auto group = swarm::process::Cgroup::current();
        require_isolated_scope(group);
        swarm::initiator::NodeRegistry registry;
        swarm::initiator::HttpServer server(registry, 0);
        if (!server.bind()) {
            throw std::runtime_error("Could not bind the initiator HTTP server");
        }
        std::jthread listener([&server](const std::stop_token& token) {
            const std::stop_callback stop(token, [&server] { server.stop(); });
            server.run();
        });
        std::cout << "ready " << getpid() << ' ' << server.address() << std::endl;
        expect_command("start");
        run_engine(group, argv[1]);
        expect_command("finish");
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return EXIT_FAILURE;
    }
    return EXIT_SUCCESS;
}
