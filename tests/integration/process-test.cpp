#include "process/process.hpp"

#include <fcntl.h>
#include <gtest/gtest.h>
#include <poll.h>
#include <pthread.h>
#include <sys/wait.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <iterator>
#include <string>
#include <system_error>

#include "process/runtime_paths.hpp"

namespace swarm::process {
namespace {

using namespace std::chrono_literals;

int oom_score_adj(pid_t pid) {
    std::ifstream input("/proc/" + std::to_string(pid) + "/oom_score_adj");
    int score = 0;
    input.exceptions(std::ios::failbit | std::ios::badbit);
    input >> score;
    return score;
}

std::string cgroups_of(pid_t pid) {
    std::ifstream input("/proc/" + std::to_string(pid) + "/cgroup");
    input.exceptions(std::ios::failbit | std::ios::badbit);
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>{}};
}

void expect_reaped(pid_t pid) {
    int status = 0;
    EXPECT_EQ(waitpid(pid, &status, WNOHANG), -1);
    EXPECT_EQ(errno, ECHILD);
}

// Each shell stops itself once its TERM handler is ready.
bool resume_when_ready(pid_t pid) {
    int status = 0;
    return waitpid(pid, &status, WUNTRACED) == pid && WIFSTOPPED(status) && kill(pid, SIGCONT) == 0;
}

TEST(RuntimePathsTest, ResolvesInstalledToolsBeforeBuildTreeFromAnUnrelatedDirectory) {
    namespace fs = std::filesystem;
    auto pattern = (fs::temp_directory_path() / "swarm-paths-XXXXXX").string();
    ASSERT_NE(::mkdtemp(pattern.data()), nullptr);
    const fs::path root{pattern};
    const auto bin = root / "bin";
    const auto external = root / "llama_cpp_build/bin";
    fs::create_directories(bin);
    fs::create_directories(external);
    for (const auto* name : {"llama-server", "ggml-rpc-server"}) {
        // With neither tool present, errors must identify the expected installation path.
        EXPECT_EQ(llama_tool(bin, name), bin / name);
        fs::create_symlink("/bin/true", external / name);
        EXPECT_EQ(llama_tool(bin, name), external / name);
        fs::create_symlink("/bin/true", bin / name);
        EXPECT_EQ(llama_tool(bin, name), bin / name);
    }
    fs::remove_all(root);
}

TEST(RuntimePathsTest, FindsCpuModulesBesideRpcSymlinkTargetUnlessDirectoryIsOverridden) {
    namespace fs = std::filesystem;
    auto pattern = (fs::temp_directory_path() / "swarm-rpc-paths-XXXXXX").string();
    ASSERT_NE(::mkdtemp(pattern.data()), nullptr);
    const fs::path root{pattern};
    const auto bin = root / "bin";
    const auto external = root / "llama_cpp_build/bin";
    fs::create_directories(bin);
    fs::create_directories(external);
    std::ofstream(external / "ggml-rpc-server").put('x');
    std::ofstream(external / "libggml-cpu-vm.so").put('x');
    fs::create_symlink("../llama_cpp_build/bin/ggml-rpc-server", bin / "ggml-rpc-server");

    EXPECT_TRUE(fs::exists(rpc_server(bin).parent_path() / "libggml-cpu-vm.so"));
    EXPECT_EQ(rpc_server(bin, ""), rpc_server(bin));
    EXPECT_EQ(rpc_server(bin, bin.c_str()), bin / "ggml-rpc-server");
    fs::remove_all(root);
}

TEST(ChildProcessTest, PreservesArgumentsAndExitCode) {
    auto child = ChildProcess::spawn(
        Role::Rpc, "/bin/sh",
        {"-c", R"(test "$#" = 2 && test "$1" = 'a b' && test -z "$2" && exit 37)", "test", "a b", ""});
    const auto result = child.wait();
    ASSERT_TRUE(result);
    EXPECT_EQ(result->kind, ExitStatus::Kind::Exited);
    EXPECT_EQ(result->value, 37);
}

TEST(ChildProcessTest, RaisesOnlyEngineOomScore) {
    const int original = oom_score_adj(getpid());
    auto engine = ChildProcess::spawn(Role::Engine, "/bin/sleep", {"10"});
    auto rpc = ChildProcess::spawn(Role::Rpc, "/bin/sleep", {"10"});
    EXPECT_EQ(oom_score_adj(engine.pid()), 500);
    EXPECT_EQ(oom_score_adj(rpc.pid()), original);
    EXPECT_EQ(oom_score_adj(getpid()), original);
}

TEST(ChildProcessTest, EngineAndRpcInheritParentCgroup) {
    const auto parent_groups = cgroups_of(getpid());
    ASSERT_FALSE(parent_groups.empty());
    auto engine = ChildProcess::spawn(Role::Engine, "/bin/sleep", {"10"});
    auto rpc = ChildProcess::spawn(Role::Rpc, "/bin/sleep", {"10"});
    EXPECT_EQ(cgroups_of(engine.pid()), parent_groups);
    EXPECT_EQ(cgroups_of(rpc.pid()), parent_groups);
}

TEST(ChildProcessTest, RestoresTermWhenParentIgnoresAndBlocksIt) {
    const pid_t supervisor = fork();
    ASSERT_GE(supervisor, 0);
    if (supervisor == 0) {
        sigset_t blocked{};
        sigemptyset(&blocked);
        sigaddset(&blocked, SIGTERM);
        struct sigaction ignored {};
        ignored.sa_handler = SIG_IGN;
        if (pthread_sigmask(SIG_BLOCK, &blocked, nullptr) != 0 || sigaction(SIGTERM, &ignored, nullptr) != 0) {
            _exit(1);
        }
        try {
            auto child = ChildProcess::spawn(Role::Rpc, "/bin/sleep", {"10"});
            child.stop();
            const auto result = child.wait();
            _exit(result && result->kind == ExitStatus::Kind::Signaled && result->value == SIGTERM ? 0 : 1);
        } catch (const std::system_error&) {
            _exit(1);
        }
    }
    int status = 0;
    ASSERT_EQ(waitpid(supervisor, &status, 0), supervisor);
    ASSERT_TRUE(WIFEXITED(status));
    EXPECT_EQ(WEXITSTATUS(status), 0);
}

TEST(ChildProcessTest, StopsCooperativeChildWithTerm) {
    auto child = ChildProcess::spawn(Role::Rpc, "/bin/sh",
                                     {"-c", "trap 'exit 42' TERM; kill -STOP $$; while :; do sleep 0.05; done"});
    ASSERT_TRUE(resume_when_ready(child.pid()));
    child.stop();
    const auto result = child.wait();
    ASSERT_TRUE(result);
    EXPECT_EQ(result->kind, ExitStatus::Kind::Exited);
    EXPECT_EQ(result->value, 42);
}

TEST(ChildProcessTest, EscalatesAfterTwoSecondsWhenTermIsIgnored) {
    auto child = ChildProcess::spawn(Role::Rpc, "/bin/sh", {"-c", "trap '' TERM; kill -STOP $$; exec /bin/sleep 10"});
    ASSERT_TRUE(resume_when_ready(child.pid()));
    const auto start = std::chrono::steady_clock::now();
    child.stop();
    EXPECT_GE(std::chrono::steady_clock::now() - start, 2s);
    const auto result = child.wait();
    ASSERT_TRUE(result);
    EXPECT_EQ(result->kind, ExitStatus::Kind::Signaled);
    EXPECT_EQ(result->value, SIGKILL);
}

TEST(ChildProcessTest, ExitsWhenSpawningThreadDies) {
    auto child =
        std::async(std::launch::async, [] { return ChildProcess::spawn(Role::Rpc, "/bin/sleep", {"10"}); }).get();
    pollfd event{child.pidfd(), POLLIN, 0};
    ASSERT_EQ(poll(&event, 1, 2000), 1);
    const auto result = child.wait();
    ASSERT_TRUE(result);
    EXPECT_EQ(result->kind, ExitStatus::Kind::Signaled);
    EXPECT_EQ(result->value, SIGKILL);
}

TEST(ChildProcessTest, StopsAlreadyExitedChildAndClosesDescriptor) {
    auto child = ChildProcess::spawn(Role::Rpc, "/bin/true");
    const auto pid = child.pid();
    const int descriptor = child.pidfd();
    ASSERT_GE(descriptor, 0);
    pollfd event{descriptor, POLLIN, 0};
    ASSERT_EQ(poll(&event, 1, 2000), 1);

    child.stop();
    child.stop();
    const auto result = child.wait();
    ASSERT_TRUE(result);
    EXPECT_EQ(result->kind, ExitStatus::Kind::Exited);
    EXPECT_EQ(result->value, 0);
    EXPECT_EQ(child.pidfd(), -1);
    ASSERT_EQ(poll(&event, 1, 0), 1);
    EXPECT_EQ(event.revents, POLLNVAL);
    expect_reaped(pid);
}

TEST(ChildProcessTest, DestructorReapsRunningChild) {
    pid_t pid = -1;
    {
        auto child = ChildProcess::spawn(Role::Rpc, "/bin/sleep", {"10"});
        pid = child.pid();
    }
    expect_reaped(pid);
}

TEST(ChildProcessTest, AcceptsExternalReap) {
    auto child = ChildProcess::spawn(Role::Rpc, "/bin/true");
    ASSERT_EQ(waitpid(child.pid(), nullptr, 0), child.pid());
    child.stop();
    EXPECT_FALSE(child.wait());
    EXPECT_EQ(child.pidfd(), -1);
}

TEST(ChildProcessTest, FailedExecLeavesNoChildrenOrDescriptors) {
    auto count_descriptors = [] {
        return std::distance(std::filesystem::directory_iterator("/proc/self/fd"),
                             std::filesystem::directory_iterator{});
    };
    const auto original = count_descriptors();
    std::error_code launch_error;
    try {
        auto child = ChildProcess::spawn(Role::Rpc, "/dev/null/missing");
    } catch (const std::system_error& error) {
        launch_error = error.code();
    }
    EXPECT_EQ(launch_error, std::errc::not_a_directory);
    EXPECT_EQ(count_descriptors(), original);
    expect_reaped(-1);
}

TEST(ChildProcessTest, CapturesCombinedStdoutAndStderr) {
    auto child = swarm::process::ChildProcess::spawn(swarm::process::Role::Engine, "/bin/sh",
                                                     {"-c",
                                                      "printf 'stdout-marker\\n'; "
                                                      "printf 'stderr-marker\\n' >&2"});

    const int fd = child.release_output_fd();

    ASSERT_GE(fd, 0);

    std::string output;
    std::array<char, 1024> buffer{};

    const auto status = child.wait();

    ASSERT_TRUE(status.has_value());
    EXPECT_EQ(status->kind, swarm::process::ExitStatus::Kind::Exited);
    EXPECT_EQ(status->value, 0);

    // Процесс уже завершён, поэтому pipe должен содержать весь вывод.
    while (true) {
        const auto count = read(fd, buffer.data(), buffer.size());

        if (count > 0) {
            output.append(buffer.data(), static_cast<std::size_t>(count));
            continue;
        }

        if (count == 0) {
            break;
        }

        if (errno == EINTR || errno == EAGAIN) {
            continue;
        }

        FAIL() << "read() failed: " << std::system_error(errno, std::generic_category()).what();
    }

    close(fd);

    EXPECT_NE(output.find("stdout-marker"), std::string::npos);
    EXPECT_NE(output.find("stderr-marker"), std::string::npos);
}

}  // namespace
}  // namespace swarm::process
