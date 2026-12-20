
#include <fcntl.h>
#include <pthread.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <csignal>
#include <cstring>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <vector>

#include "process.hpp"

namespace swarm::process {
namespace {

using Operation = std::array<char, 40>;

struct LaunchError {
    int number;
    Operation operation;
};

[[noreturn]] void fail_child(int socket, const Operation& operation) noexcept {
    const LaunchError failure{errno, operation};
    TEMP_FAILURE_RETRY(send(socket, &failure, sizeof(failure), MSG_NOSIGNAL));
    _exit(127);
}

void redirect_output(int pipe_write) noexcept {
    if (dup2(pipe_write, STDOUT_FILENO) < 0) {
        _exit(127);
    }

    if (dup2(pipe_write, STDERR_FILENO) < 0) {
        _exit(127);
    }

    if (pipe_write != STDOUT_FILENO && pipe_write != STDERR_FILENO) {
        close(pipe_write);
    }
}

void set_engine_oom_score(int socket) noexcept {
    auto file = static_cast<int>(TEMP_FAILURE_RETRY(open("/proc/self/oom_score_adj", O_WRONLY | O_CLOEXEC)));
    if (file < 0) {
        fail_child(socket, {"open oom_score_adj"});
    }
    constexpr std::string_view score = "500";
    auto written = TEMP_FAILURE_RETRY(write(file, score.data(), score.size()));
    if (written != static_cast<ssize_t>(score.size())) {
        if (written >= 0) {
            errno = EIO;
        }
        fail_child(socket, {"write oom_score_adj"});
    }
    close(file);
}

struct ChildFileDescriptors {
    int socket = -1;
    int pipe_write = -1;
};

[[noreturn]] void exec_child(ChildFileDescriptors fds, Role role, pid_t parent, char* const* argv) noexcept {
    if (prctl(PR_SET_PDEATHSIG, SIGKILL, 0L, 0L, 0L) < 0) {
        fail_child(fds.socket, {"prctl(PR_SET_PDEATHSIG)"});
    }
    if (getppid() != parent) {
        _exit(127);
    }

    // The parent releases the child only after acquiring its pidfd.
    char start{};
    auto received = TEMP_FAILURE_RETRY(recv(fds.socket, &start, sizeof(start), 0));
    if (received != sizeof(start)) {
        _exit(127);
    }

    // The event loop may have blocked or ignored SIGTERM for its own shutdown.
    struct sigaction action {};
    action.sa_handler = SIG_DFL;
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGTERM, &action, nullptr) < 0) {
        fail_child(fds.socket, {"sigaction(SIGTERM)"});
    }
    sigset_t signals;
    sigemptyset(&signals);
    sigaddset(&signals, SIGTERM);
    const int mask_error = pthread_sigmask(SIG_UNBLOCK, &signals, nullptr);
    if (mask_error != 0) {
        errno = mask_error;
        fail_child(fds.socket, {"unblock SIGTERM"});
    }
    if (role == Role::Engine) {
        set_engine_oom_score(fds.socket);
    }
    redirect_output(fds.pipe_write);
    execv(argv[0], argv);
    fail_child(fds.socket, {"execv"});
}

std::vector<char*> make_argv(std::string& executable, std::vector<std::string>& arguments) {
    std::vector<char*> argv;
    argv.reserve(arguments.size() + 2);
    auto append = [&argv](std::string& argument) {
        if (std::strlen(argument.c_str()) != argument.size()) {
            throw std::invalid_argument("process argument contains NUL");
        }
        argv.push_back(argument.data());
    };
    append(executable);
    for (auto& argument : arguments) {
        append(argument);
    }
    argv.push_back(nullptr);
    return argv;
}

class LaunchSocket {
   public:
    explicit LaunchSocket(int fd) noexcept : fd_(fd) {}
    ~LaunchSocket() { close(fd_); }
    LaunchSocket(const LaunchSocket&) = delete;
    LaunchSocket& operator=(const LaunchSocket&) = delete;
    LaunchSocket(LaunchSocket&&) = delete;
    LaunchSocket& operator=(LaunchSocket&&) = delete;

    void start(const std::string& executable) const {
        constexpr char start = 1;
        auto sent = TEMP_FAILURE_RETRY(send(fd_, &start, sizeof(start), MSG_NOSIGNAL));
        if (sent < 0 && errno != EPIPE && errno != ECONNRESET) {
            throw std::system_error(errno, std::generic_category(), "send launch permission");
        }

        LaunchError failure{};
        auto received = TEMP_FAILURE_RETRY(recv(fd_, &failure, sizeof(failure), 0));
        if (received == 0 || (received < 0 && errno == ECONNRESET)) {
            return;  // Close-on-exec or early child exit.
        }
        if (received != sizeof(failure)) {
            throw std::system_error(received < 0 ? errno : EIO, std::generic_category(), "receive launch result");
        }
        throw std::system_error(failure.number, std::generic_category(),
                                std::string(failure.operation.data()) + " " + executable);
    }

   private:
    int fd_;
};

}  // namespace

ChildProcess ChildProcess::spawn(Role role, std::string executable, std::vector<std::string> arguments) {
    auto argv = make_argv(executable, arguments);
    char* const* raw_argv = argv.data();

    std::array<int, 2> sockets{};

    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sockets.data()) < 0) {
        throw std::system_error(errno, std::generic_category(), "socketpair");
    }

    std::array<int, 2> output_pipe{};

    if (pipe2(output_pipe.data(), O_CLOEXEC) < 0) {
        const int error = errno;

        close(sockets[0]);
        close(sockets[1]);

        throw std::system_error(error, std::generic_category(), "pipe2");
    }

    const pid_t parent = getpid();

    const pid_t pid = fork();

    if (pid == 0) {
        close(sockets[0]);
        close(output_pipe[0]);

        exec_child(
            ChildFileDescriptors{
                .socket = sockets[1],
                .pipe_write = output_pipe[1],
            },
            role, parent, raw_argv);
    }

    const int fork_error = errno;

    close(sockets[1]);
    close(output_pipe[1]);

    LaunchSocket channel(sockets[0]);

    if (pid < 0) {
        close(output_pipe[0]);

        throw std::system_error(fork_error, std::generic_category(), "fork");
    }

    // Make the parent read end non-blocking.
    const int flags = fcntl(output_pipe[0], F_GETFL, 0);

    if (flags < 0 || fcntl(output_pipe[0], F_SETFL, flags | O_NONBLOCK) < 0) {
        const int error = errno;

        close(output_pipe[0]);

        // We already have a child. Do not leave it orphaned.
        ::kill(pid, SIGKILL);
        TEMP_FAILURE_RETRY(waitpid(pid, nullptr, 0));

        throw std::system_error(error, std::generic_category(), "fcntl(O_NONBLOCK)");
    }

    ChildProcess child(pid);

    child.output_fd_ = output_pipe[0];

    child.pidfd_ = static_cast<int>(TEMP_FAILURE_RETRY(syscall(SYS_pidfd_open, pid, 0)));

    if (child.pidfd_ < 0) {
        const int error = errno;

        if (error == ESRCH) {
            return child;
        }

        close(std::exchange(child.output_fd_, -1));

        shutdown(sockets[0], SHUT_WR);

        TEMP_FAILURE_RETRY(waitpid(pid, nullptr, 0));

        throw std::system_error(error, std::generic_category(), "pidfd_open");
    }

    channel.start(executable);

    return child;
}

}  // namespace swarm::process