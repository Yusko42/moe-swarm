#include <fcntl.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>

namespace {
[[noreturn]] void fail(const char* operation) {
    std::perror(operation);
    std::_Exit(127);
}
}  // namespace

// Внутренний помощник: fork/pidfd/PDEATHSIG выполняет process, здесь только подготовка exec RPC.
int main(int argc, char** argv) {
    if (argc < 3 || argv[1][0] != '/' || argv[2][0] != '/') return 2;
    const int file = ::open(argv[1], O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (file < 0) fail("open RPC output");
    const int output = ::fcntl(file, F_DUPFD_CLOEXEC, 3);
    ::close(file);
    if (output < 0) fail("duplicate RPC output");
    if (::dup2(output, STDOUT_FILENO) < 0 || ::dup2(output, STDERR_FILENO) < 0) fail("redirect RPC output");
    ::close(output);
    if (::setenv("GGML_RPC_NO_RDMA", "1", 1) != 0) fail("disable RDMA");
    ::execv(argv[2], argv + 2);
    fail("exec RPC");
}
