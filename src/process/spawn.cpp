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
#include <system_error>

#include "process.hpp"

namespace swarm::process {
namespace {

struct LaunchError {
    int number;
    char operation[40];
};

template <std::size_t N>
[[noreturn]] void fail_child(int socket, const char (&operation)[N]) noexcept {
    LaunchError failure{errno, {}};
    static_assert(N <= sizeof(failure.operation));
    std::memcpy(failure.operation, operation, N);
    TEMP_FAILURE_RETRY(send(socket, &failure, sizeof(failure), MSG_NOSIGNAL));
    _exit(127);
}

void set_engine_oom_score(int socket) noexcept {
    auto file = static_cast<int>(TEMP_FAILURE_RETRY(open("/proc/self/oom_score_adj", O_WRONLY | O_CLOEXEC)));
    if (file < 0) {
        fail_child(socket, "open oom_score_adj");
    }
    constexpr char score[] = "500";
    constexpr auto length = sizeof(score) - 1;
    auto written = TEMP_FAILURE_RETRY(write(file, score, length));
    if (written != length) {
        if (written >= 0) {
            errno = EIO;
        }
        fail_child(socket, "write oom_score_adj");
    }
    close(file);
}

[[noreturn]] void exec_child(int socket, Role role, pid_t parent, char* const* argv) noexcept {
    if (prctl(PR_SET_PDEATHSIG, SIGKILL, 0L, 0L, 0L) < 0) {
        fail_child(socket, "prctl(PR_SET_PDEATHSIG)");
    }
    if (getppid() != parent) {
        _exit(127);
    }

    // The parent releases the child only after acquiring its pidfd.
    char start{};
    auto received = TEMP_FAILURE_RETRY(recv(socket, &start, sizeof(start), 0));
    if (received != sizeof(start)) {
        _exit(127);
    }

    // The event loop may have blocked or ignored SIGTERM for its own shutdown.
    struct sigaction action {};
    action.sa_handler = SIG_DFL;
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGTERM, &action, nullptr) < 0) {
        fail_child(socket, "sigaction(SIGTERM)");
    }
    sigset_t signals;
    sigemptyset(&signals);
    sigaddset(&signals, SIGTERM);
    const int mask_error = pthread_sigmask(SIG_UNBLOCK, &signals, nullptr);
    if (mask_error != 0) {
        errno = mask_error;
        fail_child(socket, "unblock SIGTERM");
    }
    if (role == Role::Engine) {
        set_engine_oom_score(socket);
    }
    execv(argv[0], argv);
    fail_child(socket, "execv");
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
                                std::string(failure.operation) + " " + executable);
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
    pid_t parent = getpid();
    pid_t pid = fork();
    if (pid == 0) {
        close(sockets[0]);
        exec_child(sockets[1], role, parent, raw_argv);
    }
    const int fork_error = errno;
    close(sockets[1]);
    LaunchSocket channel(sockets[0]);
    if (pid < 0) {
        throw std::system_error(fork_error, std::generic_category(), "fork");
    }

    ChildProcess child(pid);
    child.pidfd_ = static_cast<int>(TEMP_FAILURE_RETRY(syscall(SYS_pidfd_open, pid, 0)));
    if (child.pidfd_ < 0) {
        const int error = errno;
        if (error == ESRCH) {
            return child;
        }
        shutdown(sockets[0], SHUT_WR);
        TEMP_FAILURE_RETRY(waitpid(pid, nullptr, 0));
        throw std::system_error(error, std::generic_category(), "pidfd_open");
    }
    channel.start(executable);
    return child;
}

}  // namespace swarm::process
