#pragma once  // NOLINT(llvm-header-guard)

#include <string>

#include "loop/event_loop.hpp"
#include "net/http_server.hpp"

namespace swarm::initiator {

// Initiator's HTTP server. Thin wrapper over swarm::net::HttpServer that
// registers the agent routes (/agent/v1/join, /agent/v1/heartbeat) and
// dispatches request bodies through EventLoop so that state mutation stays
// on the io thread (see loop/README.md).
class HttpServer {
   public:
    HttpServer(EventLoop& loop, int port);
    ~HttpServer() = default;

    HttpServer(const HttpServer&) = delete;
    HttpServer& operator=(const HttpServer&) = delete;
    HttpServer(HttpServer&&) = delete;
    HttpServer& operator=(HttpServer&&) = delete;

    // Binds, starts accept loop, caches LAN address. Returns false if the
    // port is busy or bind fails (ФТ-1 п.5.3).
    bool bind();

    [[nodiscard]] const std::string& address() const { return address_; }
    [[nodiscard]] int port() const { return bound_port_; }

   private:
    EventLoop& loop_;
    swarm::net::HttpServer server_;
    int requested_port_;
    int bound_port_ = 0;
    std::string address_;
};

}  // namespace swarm::initiator