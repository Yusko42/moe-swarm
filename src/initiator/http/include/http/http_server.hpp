#pragma once  // NOLINT(llvm-header-guard)

#include <memory>
#include <string>

#include "http/static_files.hpp"
#include "loop/event_loop.hpp"

namespace swarm::initiator::http {

// Initiator's HTTP server. Registers the HTTP routes and dispatches request
// bodies through EventLoop so that state mutation stays on the io thread.
// Contract: the EventLoop must outlive HttpServer and all active sessions.
class HttpServer {
   public:
    HttpServer(EventLoop& loop, int port, const StaticOptions& static_options = {}, const std::string& bind_host = {});
    ~HttpServer() = default;

    HttpServer(const HttpServer&) = delete;
    HttpServer& operator=(const HttpServer&) = delete;
    HttpServer(HttpServer&&) = delete;
    HttpServer& operator=(HttpServer&&) = delete;

    // Binds, starts accept loop, caches LAN address. Returns false if the
    // port is busy or bind fails (ФТ-1 п.5.3).
    bool bind();

    [[nodiscard]] const std::string& address() const;
    [[nodiscard]] int port() const;

   private:
    struct Impl;
    std::shared_ptr<Impl> impl_;
};

}  // namespace swarm::initiator::http
