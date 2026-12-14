#pragma once

#include <cstdint>
#include <stdexcept>

namespace swarm::process {

#ifdef __linux__
// Acknowledge re-exec before application argument validation can exit.
void verify_scope_startup();
// Call before creating threads or children. May re-exec the current command.
void ensure_memory_scope(std::uint64_t memory_bytes);
#else
inline void verify_scope_startup() {}
inline void ensure_memory_scope(std::uint64_t) {
    throw std::runtime_error("cgroup_unavailable: для запуска swarm требуется Linux с cgroup v2 и systemd.");
}
#endif

}  // namespace swarm::process
