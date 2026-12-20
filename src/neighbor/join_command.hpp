#pragma once  // NOLINT(llvm-header-guard)

#include <string>

#include "join_options.hpp"

namespace CLI {
class App;
}

namespace swarm::neighbor {

struct JoinCliArguments {
    std::string address{};
    std::string memory{};
};

CLI::App& add_join_command(CLI::App& app, JoinCliArguments& args);
int run_join(const JoinArguments& args);

}  // namespace swarm::neighbor
