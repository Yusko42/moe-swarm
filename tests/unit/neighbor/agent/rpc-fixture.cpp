#include <arpa/inet.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <unistd.h>

#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>
#include <string_view>

int main(int argc, char** argv) {
    if (argc != 9 || std::string_view(argv[1]) != "-H" || std::string_view(argv[3]) != "-p" ||
        std::string_view(argv[5]) != "-m" || std::string_view(argv[7]) != "-t")
        return 1;
    const auto memory = std::stoul(argv[6]);
    const auto threads = std::stoul(argv[8]);
    if (memory == 0 || threads == 0) return 1;
    const auto* rdma = std::getenv("GGML_RPC_NO_RDMA");
    const auto* log = std::getenv("SWARM_AGENT_TEST_LOG");
    if (rdma == nullptr || std::string_view(rdma) != "1" || log == nullptr) return 2;
    const auto descriptor = ::socket(AF_INET, SOCK_STREAM, 0);
    if (descriptor < 0) return 3;
    const int reuse = 1;
    if (::setsockopt(descriptor, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) < 0) return 3;
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(static_cast<std::uint16_t>(std::stoul(argv[4])));
    if (inet_pton(AF_INET, argv[2], &address.sin_addr) != 1 ||
        ::bind(descriptor, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) < 0 ||
        ::listen(descriptor, 4) < 0)
        return 4;
    std::signal(SIGTERM, SIG_IGN);
    {
        int death_signal = 0;
        if (::prctl(PR_GET_PDEATHSIG, &death_signal) < 0) return 6;
        std::ifstream membership("/proc/self/cgroup");
        std::string group;
        std::getline(membership, group);
        std::ofstream metadata(std::string(log) + ".meta", std::ios::app);
        metadata << ::getpid() << ' ' << ::getppid() << ' ' << death_signal << ' ' << rdma << ' ' << memory << ' '
                 << threads << ' ' << argv[2] << ' ' << argv[4] << ' ' << group << '\n';
    }
    {
        std::ofstream output(log, std::ios::app);
        output << ::getpid() << '\n';
    }
    std::fputs("rpc stdout marker\n", stdout);
    std::fflush(stdout);
    std::fputs("rpc stderr marker\n", stderr);
    std::fflush(stderr);
    for (;;) {
        const auto client = ::accept(descriptor, nullptr, nullptr);
        if (client < 0) return 5;
        ::close(client);
    }
}
