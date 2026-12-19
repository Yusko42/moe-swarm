#include "process.hpp"

#include <poll.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <csignal>
#include <system_error>
#include <utility>

// Include after sys/wait.h: older glibc omits P_PIDFD, and Linux defines the wait IDs as macros.
#include <linux/wait.h>

namespace swarm::process {
namespace {

using Clock = std::chrono::steady_clock;
constexpr auto kStopGrace = std::chrono::seconds{2};
constexpr auto kPidfdIdType = static_cast<idtype_t>(P_PIDFD);

void send_signal(int pidfd, int signal) {
    if (TEMP_FAILURE_RETRY(syscall(SYS_pidfd_send_signal, pidfd, signal, nullptr, 0)) < 0 && errno != ESRCH) {
        throw std::system_error(errno, std::generic_category(), "pidfd_send_signal");
    }
}

bool exited_before(int pidfd, Clock::time_point deadline) {
    pollfd descriptor{pidfd, POLLIN, 0};
    for (;;) {
        auto remaining = std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now());
        if (remaining.count() <= 0) {
            return false;
        }
        int ready = poll(&descriptor, 1, static_cast<int>(remaining.count()));
        if (ready >= 0) {
            if (descriptor.revents == POLLNVAL) {
                throw std::system_error(EBADF, std::generic_category(), "poll(pidfd)");
            }
            return ready > 0;
        }
        if (errno != EINTR) {
            throw std::system_error(errno, std::generic_category(), "poll(pidfd)");
        }
    }
}

}  // namespace

ChildProcess::ChildProcess(ChildProcess&& other) noexcept
    : pid_(std::exchange(other.pid_, -1)),
      pidfd_(std::exchange(other.pidfd_, -1)),
      output_fd_(std::exchange(other.output_fd_, -1)),
      status_(other.status_) {}

ChildProcess& ChildProcess::operator=(ChildProcess&& other) noexcept {
    ChildProcess previous(std::move(other));

    std::swap(pid_, previous.pid_);
    std::swap(pidfd_, previous.pidfd_);
    std::swap(output_fd_, previous.output_fd_);
    std::swap(status_, previous.status_);

    return *this;
}

ChildProcess::~ChildProcess() {
    try {
        stop();
    } catch (...) {
        // Best-effort child cleanup.
        if (pidfd_ >= 0) {
            if (TEMP_FAILURE_RETRY(syscall(SYS_pidfd_send_signal, pidfd_, SIGKILL, nullptr, 0)) == 0 ||
                errno == ESRCH) {
                siginfo_t info{};

                TEMP_FAILURE_RETRY(waitid(kPidfdIdType, static_cast<id_t>(pidfd_), &info, WEXITED));
            }

            close(pidfd_);
            pidfd_ = -1;
        }
    }

    if (output_fd_ >= 0) {
        close(output_fd_);
        output_fd_ = -1;
    }
}

std::optional<ExitStatus> ChildProcess::wait() {
    if (pidfd_ < 0) {
        return status_;
    }
    siginfo_t info{};
    if (TEMP_FAILURE_RETRY(waitid(kPidfdIdType, static_cast<id_t>(pidfd_), &info, WEXITED)) == 0) {
        auto kind = info.si_code == CLD_EXITED ? ExitStatus::Kind::Exited : ExitStatus::Kind::Signaled;
        status_ = ExitStatus{kind, info.si_status};
    } else if (errno != ECHILD) {
        throw std::system_error(errno, std::generic_category(), "waitid(P_PIDFD)");
    }
    close(std::exchange(pidfd_, -1));
    return status_;
}

void ChildProcess::stop() {
    if (pidfd_ < 0) {
        return;
    }
    send_signal(pidfd_, SIGTERM);
    if (!exited_before(pidfd_, Clock::now() + kStopGrace)) {
        send_signal(pidfd_, SIGKILL);
    }
    static_cast<void>(wait());
}

}  // namespace swarm::process
