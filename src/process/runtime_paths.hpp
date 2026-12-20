#pragma once  // NOLINT(llvm-header-guard)

#include <filesystem>
#include <string_view>

namespace swarm::process {

// Installed packages keep the tools next to swarm. A build tree keeps them
// in the external project's bin directory. Never search the caller's cwd.
inline std::filesystem::path llama_tool(const std::filesystem::path& bin, std::string_view name) {
    const auto installed = bin / name;
    const auto built = bin.parent_path() / "llama_cpp_build/bin" / name;
    return !std::filesystem::exists(installed) && std::filesystem::exists(built) ? built : installed;
}

}  // namespace swarm::process
