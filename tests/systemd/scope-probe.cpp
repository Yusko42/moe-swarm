#include <cstdint>
#include <cstdlib>
#include <exception>
#include <iostream>

#include "process/cgroup.hpp"
#include "process/memory_scope.hpp"

int main(int argc, char** argv) {
    if (argc != 2) {
        return EXIT_FAILURE;
    }
    try {
        constexpr std::uint64_t memory_bytes = 128ULL * 1024 * 1024;
        swarm::process::ensure_memory_scope(memory_bytes);
        const auto group = swarm::process::Cgroup::current();
        const auto metrics = group.read_metrics();
        std::cout << group.directory().string() << '\n'
                  << metrics.limits.memory_max.value() << '\n'
                  << metrics.limits.swap_max.value() << '\n'
                  << metrics.limits.oom_group << '\n'
                  << argv[1] << '\n';
        return EXIT_SUCCESS;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return EXIT_FAILURE;
    }
}
