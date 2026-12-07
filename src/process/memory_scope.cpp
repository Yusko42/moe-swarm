#include "memory_scope.hpp"

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <system_error>
#include <vector>

#include "cgroup.hpp"

namespace swarm::process {
namespace {

constexpr auto kStartupMarker = "SWARM_SCOPE_STARTUP";

[[noreturn]] void fail(const char* operation, int error) {
    throw CgroupUnavailable(std::string(operation) + ": " + std::generic_category().message(error));
}

std::string unit_properties(const std::filesystem::path& unit, bool user_manager) {
    // Keep the command output until systemctl exits, without a temporary file on disk.
    const int output = memfd_create("swarm-unit-properties", 0);
    if (output < 0) {
        fail("memfd_create", errno);
    }
    const auto pid = fork();
    if (pid == 0) {
        if (output != STDOUT_FILENO) {
            if (dup2(output, STDOUT_FILENO) < 0) {
                _exit(127);
            }
            close(output);
        }
        execl("/usr/bin/systemctl", "systemctl", user_manager ? "--user" : "--system", "--no-pager", "show",
              "--property=ControlGroupId,OOMPolicy", "--", unit.c_str(), static_cast<char*>(nullptr));
        _exit(127);
    }
    if (pid < 0) {
        const int error = errno;
        close(output);
        fail("fork systemctl", error);
    }
    int status{};
    const auto waited = TEMP_FAILURE_RETRY(waitpid(pid, &status, 0));
    const bool auto_reaped = waited < 0 && errno == ECHILD;
    std::array<char, 256> properties{};
    const auto size = TEMP_FAILURE_RETRY(pread(output, properties.data(), properties.size(), 0));
    close(output);
    const bool succeeded = waited == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0;
    if ((!succeeded && !auto_reaped) || size <= 0 || static_cast<std::size_t>(size) == properties.size()) {
        throw CgroupUnavailable("Не удалось получить свойства юнита " + unit.string() + " через systemctl");
    }
    return {properties.data(), static_cast<std::size_t>(size)};
}

void verify_external_scope(const Cgroup& group, bool user_manager) {
    struct stat info {};
    if (stat(group.directory().c_str(), &info) < 0) {
        fail("stat cgroup", errno);
    }
    const auto unit = group.directory().filename();
    std::istringstream properties(unit_properties(unit, user_manager));
    const auto expected_id = "ControlGroupId=" + std::to_string(info.st_ino);
    bool same_group = false;
    bool continues_after_oom = false;
    std::string line;
    while (std::getline(properties, line)) {
        same_group = same_group || line == expected_id;
        continues_after_oom = continues_after_oom || line == "OOMPolicy=continue";
    }
    if (!same_group || !continues_after_oom) {
        throw CgroupUnavailable("Для текущей группы требуется юнит с OOMPolicy=continue: " + unit.string());
    }
    if (!group.contains_only_current_process_tree()) {
        throw CgroupUnavailable("Требуется отдельная группа для одного узла swarm: " + unit.string());
    }
}

std::vector<std::string> scope_command(std::uint64_t bytes, bool inherit_slice) {
    std::error_code error;
    auto executable = std::filesystem::read_symlink("/proc/self/exe", error);
    if (error) {
        throw CgroupUnavailable("/proc/self/exe: " + error.message());
    }
    std::vector<std::string> command{"systemd-run",
                                     "--user",
                                     "--scope",
                                     "--quiet",
                                     "--collect",
                                     "--no-ask-password",
                                     "--expand-environment=no",
                                     "--unit=swarm-" + std::to_string(getpid()) + ".scope",
                                     "--property=MemoryMax=" + std::to_string(bytes),
                                     "--property=MemorySwapMax=0",
                                     "--property=MemoryAccounting=yes",
                                     "--property=OOMPolicy=continue",
                                     "--",
                                     executable.string()};
    if (inherit_slice) {
        command.insert(command.begin() + 1, "--slice-inherit");
    }
    std::ifstream input("/proc/self/cmdline", std::ios::binary);
    std::string argument;
    if (!std::getline(input, argument, '\0')) {
        throw CgroupUnavailable("Не удалось прочитать /proc/self/cmdline");
    }
    while (std::getline(input, argument, '\0')) {
        command.push_back(argument);
    }
    if (input.bad()) {
        throw CgroupUnavailable("Ошибка чтения /proc/self/cmdline");
    }
    return command;
}

// systemd-run replaces the original process. Report its own startup failures while preserving the node's PID.
[[noreturn]] void watch_launcher(int socket, const std::string& diagnostic) noexcept {
    char ready{};
    if (TEMP_FAILURE_RETRY(read(socket, &ready, 1)) == 0) {
        TEMP_FAILURE_RETRY(write(STDERR_FILENO, diagnostic.data(), diagnostic.size()));
    }
    _exit(0);
}

struct StartupWatch {
    pid_t pid{};
    int socket{};
};

void finish_watch(StartupWatch watch) noexcept {
    constexpr char ready = 1;
    TEMP_FAILURE_RETRY(send(watch.socket, &ready, 1, MSG_NOSIGNAL));
    close(watch.socket);
    TEMP_FAILURE_RETRY(waitpid(watch.pid, nullptr, 0));
}

[[noreturn]] void launch_scope(std::uint64_t bytes, const std::filesystem::path& boundary, bool inherit_slice) {
    auto command = scope_command(bytes, inherit_slice);
    // Reserve the marker argument before fork. Its value identifies the short-lived diagnostic child.
    auto marker = command.insert(command.begin() + 1, "");
    std::vector<char*> argv(command.size() + 1, nullptr);
    const std::string diagnostic =
        std::string(CgroupUnavailable("systemd-run не запустил swarm в scope").what()) + '\n';
    std::array<int, 2> sockets{};
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets.data()) < 0) {
        fail("socketpair", errno);
    }
    const auto pid = fork();
    if (pid == 0) {
        close(sockets[0]);
        watch_launcher(sockets[1], diagnostic);
    }
    const int fork_error = errno;
    close(sockets[1]);
    if (pid < 0) {
        close(sockets[0]);
        fail("fork", fork_error);
    }

    StartupWatch watch{pid, sockets[0]};
    try {
        *marker = std::string("--setenv=") + kStartupMarker + "=" + std::to_string(getpid()) + " " +
                  std::to_string(pid) + " " + std::to_string(watch.socket) + " " + std::to_string(bytes) + " " +
                  boundary.string();
        for (std::size_t i = 0; i < command.size(); ++i) {
            argv[i] = command[i].data();
        }
        if (fcntl(watch.socket, F_SETFD, 0) < 0) {
            fail("fcntl", errno);
        }
        execv("/usr/bin/systemd-run", argv.data());
        fail("exec systemd-run", errno);
    } catch (...) {
        finish_watch(watch);
        throw;
    }
}

}  // namespace

void verify_scope_startup() {
    const char* value = std::getenv(kStartupMarker);  // NOLINT(concurrency-mt-unsafe): single-threaded startup.
    if (value == nullptr) {
        return;
    }
    std::istringstream marker(value);
    unsetenv(kStartupMarker);  // NOLINT(concurrency-mt-unsafe): do not pass the marker to children.
    StartupWatch watch;
    pid_t owner{};
    std::uint64_t bytes{};
    siginfo_t info{};
    if (!(marker >> owner >> watch.pid >> watch.socket >> bytes) || owner != getpid() || watch.pid <= 0 ||
        watch.socket < 0 || waitid(P_PID, static_cast<id_t>(watch.pid), &info, WEXITED | WNOHANG | WNOWAIT) < 0) {
        throw CgroupUnavailable("Некорректное состояние повторного запуска");
    }
    finish_watch(watch);
    const auto group = Cgroup::current();
    const auto limits = group.read_limits();
    if (limits.memory_max != bytes || limits.swap_max != 0 || limits.oom_group) {
        throw CgroupUnavailable("systemd не применил запрошенные свойства scope");
    }
    std::string boundary;
    if (std::getline(marker >> std::ws, boundary)) {
        const auto relative = group.directory().lexically_relative(boundary);
        if (relative.empty() || *relative.begin() == "..") {
            throw CgroupUnavailable("Новая область оказалась вне внешней группы " + boundary);
        }
    }
}

void ensure_memory_scope(std::uint64_t memory_bytes) {
    if (memory_bytes == 0) {
        throw std::invalid_argument("Лимит памяти должен быть больше нуля");
    }
    verify_scope_startup();
    const auto group = Cgroup::current();
    const auto limits = group.read_limits();
    const auto ancestors = group.ancestor_limits();
    if (ancestors.limits.memory_max && *ancestors.limits.memory_max < memory_bytes) {
        throw CgroupUnavailable("Лимит родительской группы " + std::to_string(*ancestors.limits.memory_max) +
                                " меньше запрошенных " + std::to_string(memory_bytes) + " байт");
    }
    const std::filesystem::path user_manager = "user@" + std::to_string(getuid()) + ".service";
    const bool in_user_manager = std::ranges::find(group.directory(), user_manager) != group.directory().end();
    if (limits.memory_max) {
        if (limits.memory_max != memory_bytes || limits.swap_max != 0) {
            throw CgroupUnavailable(
                "Внешняя группа имеет memory.max=" + std::to_string(*limits.memory_max) +
                ", memory.swap.max=" + (limits.swap_max ? std::to_string(*limits.swap_max) : "max") +
                ". Требуются memory.max=" + std::to_string(memory_bytes) + " и memory.swap.max=0");
        }
        if (limits.oom_group || ancestors.limits.oom_group) {
            throw CgroupUnavailable("Для общей группы swarm требуется memory.oom.group=0");
        }
        verify_external_scope(group, in_user_manager);
        return;
    }
    launch_scope(memory_bytes, ancestors.memory_boundary, in_user_manager);
}

}  // namespace swarm::process
