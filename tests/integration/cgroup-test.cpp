#include "process/cgroup.hpp"

#include <gtest/gtest.h>
#include <sys/mman.h>
#include <unistd.h>

#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>

namespace swarm::process {
namespace {

constexpr std::size_t kMiB = std::size_t{1024} * std::size_t{1024};

namespace fs = std::filesystem;

class CgroupFilesTest : public ::testing::Test {
   protected:
    void SetUp() override {
        std::string pattern = (fs::temp_directory_path() / "swarm-cgroup-XXXXXX").string();
        ASSERT_NE(mkdtemp(pattern.data()), nullptr);
        directory_ = pattern;
        write("cgroup.controllers", "memory pids\n");
        write("cgroup.type", "domain\n");
        write("memory.max", "8589934592\n");
        write("memory.swap.max", "0\n");
        write("memory.oom.group", "0\n");
    }

    void TearDown() override {
        if (!directory_.empty()) {
            fs::remove_all(directory_);
        }
    }

    void write(const fs::path& name, std::string_view value) const {
        std::ofstream output(directory_ / name);
        output.exceptions(std::ios::badbit | std::ios::failbit);
        output << value;
    }

    [[nodiscard]] Cgroup group() const { return Cgroup(directory_); }
    [[nodiscard]] const fs::path& directory() const { return directory_; }

   private:
    fs::path directory_;
};

TEST_F(CgroupFilesTest, ReadsSnapshotInKernelUnits) {
    write("memory.current", "1048576\n");
    write("memory.peak", "4194304\n");
    write("memory.events", "oom_kill 2\noom 3\nhigh 7\n");
    write("memory.stat", "anon 11\nfile 22\nsock 33\nslab 44\n");
    const std::string pressure =
        "some avg10=0.01 avg60=0.02 avg300=0.00 total=21\n"
        "full avg10=0.00 avg60=0.01 avg300=0.00 total=8\n";
    write("memory.pressure", pressure);
    write("cpu.stat", "usage_usec 100\nsystem_usec 30\nuser_usec 70\n");
    write("pids.max", "max\n");

    const auto metrics = group().read_metrics();
    EXPECT_EQ(metrics.limits.memory_max, 8589934592ULL);
    EXPECT_EQ(metrics.limits.swap_max, 0U);
    EXPECT_FALSE(metrics.limits.oom_group);
    EXPECT_EQ(metrics.memory_current, 1048576U);
    EXPECT_EQ(metrics.memory_peak, 4194304U);
    EXPECT_EQ(metrics.memory_events.at("oom_kill"), 2U);
    EXPECT_EQ(metrics.memory_events.at("oom"), 3U);
    EXPECT_EQ(metrics.memory_stat.at("slab"), 44U);
    EXPECT_EQ(metrics.memory_pressure, pressure);
    EXPECT_EQ(metrics.cpu_stat.at("usage_usec"), 100U);
    EXPECT_FALSE(metrics.pids_max);
}

TEST_F(CgroupFilesTest, ResetsMemoryPeakFile) {
    write("memory.peak", "4194304\n");

    group().reset_memory_peak();

    std::ifstream input(directory() / "memory.peak");
    char value{};
    input.get(value);
    EXPECT_EQ(value, '0');
}

TEST_F(CgroupFilesTest, DistinguishesUnlimitedFromZero) {
    write("memory.max", "max\n");
    write("memory.oom.group", "1\n");
    const auto limits = group().read_limits();
    EXPECT_FALSE(limits.memory_max);
    EXPECT_EQ(limits.swap_max, 0U);
    EXPECT_TRUE(limits.oom_group);
}

void expect_unavailable_limits(const Cgroup& group) {
    EXPECT_THROW(static_cast<void>(group.read_limits()), CgroupUnavailable);
}

TEST_F(CgroupFilesTest, RejectsInvalidLimits) {
    for (const auto* invalid : {"-1", "123kb", "1 2", "18446744073709551616", ""}) {
        write("memory.max", invalid);
        expect_unavailable_limits(group());
    }
}

TEST_F(CgroupFilesTest, ReportsMissingControllerFiles) {
    fs::remove(group().directory() / "memory.max");
    expect_unavailable_limits(group());
}

TEST_F(CgroupFilesTest, RecognizesUnrestrictedHierarchyRoot) {
    const auto root = group();
    for (const auto* file : {"cgroup.type", "memory.max", "memory.swap.max", "memory.oom.group"}) {
        fs::remove(root.directory() / file);
    }
    EXPECT_TRUE(root.is_root());
    const auto limits = root.read_limits();
    EXPECT_FALSE(limits.memory_max);
    EXPECT_FALSE(limits.swap_max);
}

TEST_F(CgroupFilesTest, DistinguishesInactiveControllerFromIncompleteLimits) {
    const auto leaf = group();
    write("cgroup.controllers", "cpu pids\n");
    for (const auto* file : {"memory.max", "memory.swap.max", "memory.oom.group"}) {
        fs::remove(leaf.directory() / file);
    }
    const auto limits = leaf.read_limits();
    EXPECT_FALSE(limits.memory_max);
    EXPECT_FALSE(limits.swap_max);
    write("memory.oom.group", "0\n");
    expect_unavailable_limits(leaf);
}

TEST_F(CgroupFilesTest, CombinesAncestorLimitsWithoutCountingLeaf) {
    const auto root = group().directory();
    fs::create_directories(root / "slice" / "child");
    write("memory.oom.group", "1\n");
    write("memory.max", "3145728\n");
    write("slice/cgroup.controllers", "memory pids\n");
    write("slice/cgroup.type", "domain\n");
    write("slice/memory.oom.group", "0\n");
    write("slice/memory.max", "4194304\n");
    write("slice/memory.swap.max", "max\n");
    write("slice/child/memory.max", "1048576\n");
    const auto inherited = Cgroup(root / "slice" / "child" / "").ancestor_limits();
    EXPECT_EQ(inherited.limits.memory_max, 3145728U);
    EXPECT_EQ(inherited.limits.swap_max, 0U);
    EXPECT_TRUE(inherited.limits.oom_group);
    EXPECT_EQ(inherited.memory_boundary, root / "slice");

    write("memory.max", "max\n");
    const auto under_slice = Cgroup(root / "slice" / "child").ancestor_limits();
    EXPECT_EQ(under_slice.limits.memory_max, 4194304U);
    EXPECT_FALSE(under_slice.limits.oom_group);
}

TEST_F(CgroupFilesTest, RejectsIncompleteEventCounters) {
    write("memory.current", "1\n");
    write("memory.peak", "2\n");
    write("memory.events", "high 1\noom 2\n");
    try {
        static_cast<void>(group().read_metrics());
        FAIL() << "missing oom_kill";
    } catch (const CgroupUnavailable& error) {
        EXPECT_NE(std::string_view(error.what()).find("memory.events"), std::string_view::npos);
    }
}

TEST(CgroupTest, TracksMemoryPeakOnTheResetDescriptorAcrossDeployments) {
    Cgroup current = Cgroup::current();
    try {
        if (!current.read_limits().memory_max.has_value()) {
            GTEST_SKIP() << "A finite cgroup memory.max is required";
        }
        current.reset_memory_peak();
    } catch (const CgroupUnavailable& error) {
        GTEST_SKIP() << "A writable cgroup is required: " << error.what();
    }

    const auto allocate_and_release = [](std::size_t size) {
        void* allocation = ::mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        EXPECT_NE(allocation, MAP_FAILED);
        if (allocation == MAP_FAILED) {
            return;
        }
        auto* bytes = static_cast<volatile unsigned char*>(allocation);
        const auto page_size = ::sysconf(_SC_PAGESIZE);
        ASSERT_GT(page_size, 0);
        for (std::size_t offset = 0; offset < size; offset += static_cast<std::size_t>(page_size)) {
            bytes[offset] = 0xA5;
        }
        EXPECT_EQ(::munmap(allocation, size), 0);
    };

    allocate_and_release(64U * kMiB);
    const auto first = current.read_metrics();
    EXPECT_GT(first.memory_peak, first.memory_current + 32U * kMiB);

    current.reset_memory_peak();
    const auto reset = current.read_metrics();
    EXPECT_LE(reset.memory_peak, reset.memory_current + 4U * kMiB);

    allocate_and_release(8U * kMiB);
    const auto second = current.read_metrics();
    EXPECT_GT(second.memory_peak, second.memory_current + 4U * kMiB);
}

TEST(CgroupTest, ResolvesCurrentMembership) {
    const auto current = Cgroup::current();
    std::ifstream members(current.directory() / "cgroup.procs");
    const auto self = getpid();
    pid_t pid{};
    while (members >> pid && pid != self) {
    }
    EXPECT_EQ(pid, self);
}

}  // namespace
}  // namespace swarm::process
