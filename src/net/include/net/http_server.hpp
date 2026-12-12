#pragma once

#include <boost/asio/awaitable.hpp>
#include <boost/asio/io_context.hpp>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string_view>

#include "net/endpoint.hpp"
#include "net/http_types.hpp"
#include "net/router.hpp"
#include "net/sse_stream.hpp"

namespace swarm::net {

struct ServerConfig {
    Endpoint bind{"0.0.0.0", 1042};
    types::Bytes max_body_bytes = 1024ULL * 1024ULL;
    types::Bytes max_header_bytes = 16ULL * 1024ULL;
    std::size_t max_header_count = 100;
    std::size_t max_connections = 64;
    std::size_t max_event_streams = 32;
    std::size_t max_requests_per_connection = 1000;
    std::chrono::milliseconds header_timeout{10'000};
    std::chrono::milliseconds body_timeout{30'000};
    std::chrono::milliseconds keep_alive_idle{60'000};
    std::chrono::milliseconds write_timeout{10'000};
    std::chrono::milliseconds shutdown_drain{2'000};
};

struct ServerStats {
    std::uint64_t accepted = 0;
    std::uint64_t requests = 0;
    std::uint64_t rejected = 0;
    std::size_t active_connections = 0;
    std::size_t active_streams = 0;
    types::Bytes bytes_read = 0;
    types::Bytes bytes_written = 0;
};

class Session;
class ResponseWriter;

using RouteHandler = std::function<boost::asio::awaitable<void>(const Request&, ResponseWriter&)>;

// Per-request response writer. Buffered responses use Content-Length; chunked
// and SSE responses switch the connection to streaming mode.
class ResponseWriter {
   public:
    struct Impl;

    ResponseWriter(const ResponseWriter&) = delete;
    ResponseWriter& operator=(const ResponseWriter&) = delete;
    ResponseWriter(ResponseWriter&&) = delete;
    ResponseWriter& operator=(ResponseWriter&&) = delete;
    ~ResponseWriter() = default;

    boost::asio::awaitable<void> send(Response response);
    boost::asio::awaitable<void> start_chunked(std::uint16_t status, Headers headers);
    boost::asio::awaitable<void> write_chunk(std::string_view data);
    boost::asio::awaitable<void> end_chunked();
    boost::asio::awaitable<std::shared_ptr<SseStream>> start_sse(SseOptions options = {});
    void abort();
    [[nodiscard]] bool headers_sent() const;

   private:
    explicit ResponseWriter(std::shared_ptr<Impl> impl);
    std::shared_ptr<Impl> impl_;

    friend class Session;
};

class HttpServer {
   public:
    struct Impl;

    explicit HttpServer(boost::asio::io_context& io, ServerConfig config = {});
    ~HttpServer() noexcept;

    HttpServer(const HttpServer&) = delete;
    HttpServer& operator=(const HttpServer&) = delete;
    HttpServer(HttpServer&& other) = delete;
    HttpServer& operator=(HttpServer&& other) = delete;

    RouteId get(std::string_view pattern, RouteHandler handler);
    RouteId post(std::string_view pattern, RouteHandler handler);
    RouteId route(HttpMethod method, std::string_view pattern, RouteHandler handler);
    void bind();
    void start();
    [[nodiscard]] boost::asio::awaitable<void> stop();

    [[nodiscard]] Endpoint local_endpoint() const;
    [[nodiscard]] ServerStats stats() const;

   private:
    std::shared_ptr<Impl> impl_;
};

}  // namespace swarm::net
