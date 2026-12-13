#include <unistd.h>

#include <cerrno>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <system_error>

#include "process/process.hpp"

int main(int argc, char** argv) {
    if (argc < 3) {
        std::cerr << "Usage: m04b-cli ENGINE SWARM [args...]\n";
        return EXIT_FAILURE;
    }
    try {
        const auto engine =
            swarm::process::ChildProcess::spawn(swarm::process::Role::Engine, argv[1], {"--wait-for-start"});
        std::cout << "child " << engine.pid() << std::endl;
        execv(argv[2], &argv[2]);
        throw std::system_error(errno, std::generic_category(), argv[2]);
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return EXIT_FAILURE;
    }
}
