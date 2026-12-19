
#pragma once

#include <sys/types.h>

#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace swarm::process {

enum class Role { Engine, Rpc };

struct ExitStatus {
    enum class Kind { Exited, Signaled };

    Kind kind;
    int value;
};

class ChildProcess {
   public:
    // Call from the long-lived event-loop thread.
    // Arguments exclude argv[0].
    [[nodiscard]] static ChildProcess spawn(Role role, std::string executable, std::vector<std::string> arguments = {});

    ChildProcess(const ChildProcess&) = delete;
    ChildProcess& operator=(const ChildProcess&) = delete;

    ChildProcess(ChildProcess&& other) noexcept;
    ChildProcess& operator=(ChildProcess&& other) noexcept;

    ~ChildProcess();

    [[nodiscard]] pid_t pid() const noexcept { return pid_; }

    // Borrowed, pollable descriptor.
    // Invalid after wait() or stop().
    [[nodiscard]] int pidfd() const noexcept { return pidfd_; }

    // Transfer ownership of the child's combined stdout/stderr pipe.
    //
    // The returned descriptor belongs to the caller.
    // It should normally be wrapped in boost::asio::posix::stream_descriptor.
    //
    // Returns -1 if output capture is unavailable or already transferred.
    [[nodiscard]] int release_output_fd() noexcept { return std::exchange(output_fd_, -1); }

    [[nodiscard]] std::optional<ExitStatus> wait();

    void stop();

   private:
    explicit ChildProcess(pid_t pid) noexcept : pid_(pid) {}

    pid_t pid_ = -1;
    int pidfd_ = -1;
    int output_fd_ = -1;

    std::optional<ExitStatus> status_;
};

}  // namespace swarm::process
