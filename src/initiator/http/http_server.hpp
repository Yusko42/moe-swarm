#pragma once  // NOLINT(llvm-header-guard)

#include <boost/asio/ip/tcp.hpp>
#include <string>

#include "loop/event_loop.hpp"
#include "registry/node_registry.hpp"

namespace swarm::initiator {

class HttpServer {
   public:
    HttpServer(EventLoop& loop, NodeRegistry& registry, int port);
    ~HttpServer() = default;

    HttpServer(const HttpServer&) = delete;
    HttpServer& operator=(const HttpServer&) = delete;
    HttpServer(HttpServer&&) = delete;
    HttpServer& operator=(HttpServer&&) = delete;

    // Binds and starts async_accept. Returns false if the port is busy or
    // bind/listen fails (ФТ-1 п.5.3).
    bool bind();

    [[nodiscard]] std::string address() const { return address_; }
    [[nodiscard]] int port() const { return bound_port_; }

   private:
    class Session;

    void do_accept();

    EventLoop& loop_;
    [[maybe_unused]] NodeRegistry& registry_;
    boost::asio::ip::tcp::acceptor acceptor_;
    int requested_port_;
    int bound_port_ = 0;
    std::string address_;
};

}  // namespace swarm::initiator