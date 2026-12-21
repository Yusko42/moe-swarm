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

inline std::filesystem::path rpc_server(const std::filesystem::path& bin, const char* override_dir = nullptr) {
    namespace fs = std::filesystem;
    const bool overridden = override_dir && *override_dir;
    const auto resolve = [&](const char* name) {
        return overridden ? fs::absolute(override_dir) / name : llama_tool(bin, name);
    };
    auto executable = resolve("ggml-rpc-server");
    if (!fs::exists(executable)) {
        const auto legacy = resolve("rpc-server");
        if (fs::exists(legacy)) executable = legacy;
    }
    // CPU modules live beside the real executable unless SWARM_RPC_DIR explicitly selects their directory.
    return overridden ? executable : fs::weakly_canonical(executable);
}

}  // namespace swarm::process
