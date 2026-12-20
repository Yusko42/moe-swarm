#include "rpc_process.hpp"

#include <poll.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <csignal>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

namespace swarm::agent::detail {
namespace {
void signal_child(int descriptor, int signal) {
    if (TEMP_FAILURE_RETRY(syscall(SYS_pidfd_send_signal, descriptor, signal, nullptr, 0)) < 0 && errno != ESRCH) {
        throw std::system_error(errno, std::generic_category(), "pidfd_send_signal");
    }
}
}  // namespace

void RpcProcess::start(const AgentConfig& config, const Desired& desired) {
    if (child_) throw std::logic_error("RPC уже запущен");
    auto launcher = config.rpc_launcher;
    if (launcher.empty()) {
        launcher = std::filesystem::read_symlink("/proc/self/exe").parent_path() / "swarm-agent-rpc-launcher";
    }
    // The pinned ggml-rpc-server has no memory flag. The agent checks the
    // RPC budget before launch and the child inherits the node's cgroup.
    std::vector<std::string> args{config.rpc_output.string(),
                                  config.rpc_executable.string(),
                                  "-H",
                                  config.rpc_listen.host,
                                  "-p",
                                  std::to_string(config.rpc_listen.port),
                                  "-t",
                                  std::to_string(desired.threads)};
    // Политика Engine в process выставляет +500 в дочернем процессе до exec; она нужна и RPC.
    child_.emplace(process::ChildProcess::spawn(process::Role::Engine, launcher.string(), std::move(args)));
    stopping_ = false;
    kill_at_.reset();
}

void RpcProcess::stop(bool force) {
    if (!child_ || (stopping_ && !force)) return;
    if (child_->pidfd() >= 0) signal_child(child_->pidfd(), force ? SIGKILL : SIGTERM);
    stopping_ = true;
    kill_at_ = force ? std::nullopt : std::optional{std::chrono::steady_clock::now() + std::chrono::seconds(2)};
}

void RpcProcess::kill_and_wait() {
    if (!child_) return;
    stop(true);
    static_cast<void>(child_->wait());
    child_.reset();
    stopping_ = false;
    kill_at_.reset();
}

std::optional<process::ExitStatus> RpcProcess::poll_exit() {
    if (!child_) return std::nullopt;
    if (kill_at_ && std::chrono::steady_clock::now() >= *kill_at_) stop(true);
    if (child_->pidfd() >= 0) {
        pollfd descriptor{child_->pidfd(), POLLIN, 0};
        const auto ready = TEMP_FAILURE_RETRY(::poll(&descriptor, 1, 0));
        if (ready < 0) throw std::system_error(errno, std::generic_category(), "poll RPC");
        if (ready == 0) return std::nullopt;
        if ((descriptor.revents & POLLNVAL) != 0) throw std::runtime_error("Недействительный pidfd RPC");
    }
    const auto status = child_->wait();
    child_.reset();
    stopping_ = false;
    kill_at_.reset();
    return status.value_or(process::ExitStatus{process::ExitStatus::Kind::Exited, 0});
}

}  // namespace swarm::agent::detail
