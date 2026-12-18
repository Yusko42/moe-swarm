#pragma once

#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>

namespace swarm::process {

class CgroupUnavailable : public std::runtime_error {
   public:
    explicit CgroupUnavailable(const std::string& reason);
};

struct CgroupLimits {
    std::optional<std::uint64_t> memory_max;
    std::optional<std::uint64_t> swap_max;
    bool oom_group{};
};

struct CgroupAncestorLimits {
    CgroupLimits limits;
    std::filesystem::path memory_boundary;  // Nearest visible ancestor with a finite memory.max.
};

using CgroupCounters = std::map<std::string, std::uint64_t>;

struct CgroupMetrics {
    CgroupLimits limits;
    std::uint64_t memory_current{};
    std::uint64_t memory_peak{};
    CgroupCounters memory_events;
    CgroupCounters memory_stat;
    // Both PSI records in the kernel format, including averages and cumulative microseconds.
    std::string memory_pressure;
    CgroupCounters cpu_stat;
    std::optional<std::uint64_t> pids_max;
};

class Cgroup {
   public:
    explicit Cgroup(const std::filesystem::path& directory);
    ~Cgroup();
    Cgroup(const Cgroup&) = delete;
    Cgroup& operator=(const Cgroup&) = delete;
    Cgroup(Cgroup&& other) noexcept;
    Cgroup& operator=(Cgroup&& other) noexcept;
    [[nodiscard]] static Cgroup current();

    [[nodiscard]] const std::filesystem::path& directory() const noexcept { return directory_; }
    [[nodiscard]] bool is_root() const;
    [[nodiscard]] bool contains_only_current_process_tree() const;
    // Limits of this cgroup. nullopt represents the kernel's "max".
    [[nodiscard]] CgroupLimits read_limits() const;
    // Tightest ancestor limits and whether an OOM at one of them can kill the whole node.
    [[nodiscard]] CgroupAncestorLimits ancestor_limits() const;
    [[nodiscard]] CgroupMetrics read_metrics() const;
    // Reset memory.peak to the current usage before a new deployment starts.
    // The descriptor stays open because cgroup v2 tracks the peak per descriptor.
    void reset_memory_peak() const;

   private:
    std::filesystem::path directory_;
    mutable int memory_peak_fd_ = -1;
};

}  // namespace swarm::process
