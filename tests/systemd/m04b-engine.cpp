#include <unistd.h>

#include <array>
#include <cstddef>
#include <cstdlib>
#include <exception>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
#include <string_view>

#include "process/cgroup.hpp"

int main(int argc, char** argv) {
    try {
        if (argc != 1) {
            if (argc != 2 || std::string_view(argv[1]) != "--wait-for-start") {
                std::cerr << "Usage: m04b-engine [--wait-for-start]\n";
                return EXIT_FAILURE;
            }
            std::string command;
            if (!std::getline(std::cin, command) || command != "start") {
                std::cerr << "Expected start on stdin\n";
                return EXIT_FAILURE;
            }
        }
        constexpr std::size_t kMiB = std::size_t{1} << 20U;
        const auto group = swarm::process::Cgroup::current();
        const auto unit = group.directory().filename().string();
        const auto limits = group.read_limits();
        int adjustment{};
        std::ifstream score("/proc/self/oom_score_adj");
        if (!unit.starts_with("m04b-") || !unit.ends_with(".scope") || limits.memory_max != 64 * kMiB ||
            limits.swap_max != 0 || limits.oom_group || !(score >> adjustment) || adjustment != 500) {
            std::cerr << "M-04b requires an m04b-*.scope with a 64 MiB limit, zero swap, "
                         "memory.oom.group=0 and oom_score_adj=500\n";
            return EXIT_FAILURE;
        }

        const auto page_size = sysconf(_SC_PAGESIZE);
        if (page_size <= 0) {
            std::cerr << "Cannot determine page size\n";
            return EXIT_FAILURE;
        }
        std::cerr << "engine_pid=" << getpid() << " ppid=" << getppid() << " oom_score_adj=" << adjustment
                  << " cgroup=" << group.directory().string() << '\n';
        constexpr std::size_t kAllocation = 96 * kMiB;
        using Pages = std::array<volatile std::byte, kAllocation>;
        const auto pages = std::make_unique_for_overwrite<Pages>();
        for (std::size_t offset = 0; offset < kAllocation; offset += static_cast<std::size_t>(page_size)) {
            (*pages)[offset] = std::byte{1};
        }
        std::cerr << "Engine touched 96 MiB without being killed\n";
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
    }
    return EXIT_FAILURE;
}