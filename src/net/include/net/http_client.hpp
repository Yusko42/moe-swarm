#pragma once

#include <boost/asio/awaitable.hpp>
#include <boost/asio/cancellation_signal.hpp>
#include <boost/asio/io_context.hpp>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>

#include "net/endpoint.hpp"
#include "net/http_types.hpp"

namespace swarm::net {

enum class ServiceClass : std::uint8_t { control, interactive, bulk };

struct ClientConfig {
    std::chrono::milliseconds connect_timeout{1'000};
    std::chrono::milliseconds response_timeout{2'000};
    std::chrono::milliseconds idle_timeout{30'000};
    std::chrono::milliseconds keep_alive_idle{60'000};
    types::Bytes max_body_bytes = 1024ULL * 1024ULL;
    std::size_t max_connections_per_endpoint = 4;
    std::size_t max_idle_per_endpoint = 2;
};

struct RequestOptions {
    ServiceClass service = ServiceClass::control;
    std::optional<std::chrono::milliseconds> connect_timeout;   // nullopt: ClientConfig::connect_timeout
    std::optional<std::chrono::milliseconds> response_timeout;  // nullopt: ClientConfig::response_timeout
    bool keep_alive = true;
    boost::asio::cancellation_slot cancel;
};

struct ClientStats {
    std::uint64_t requests = 0;
    std::uint64_t timeouts = 0;
    std::uint64_t failures = 0;
    std::uint64_t reconnects = 0;
    std::size_t active_connections = 0;
    types::Bytes bytes_read = 0;
    types::Bytes bytes_written = 0;
};

class ResponseStream {
   public:
    ResponseStream(const ResponseStream&) = delete;
    ResponseStream& operator=(const ResponseStream&) = delete;
    ResponseStream(ResponseStream&& other) noexcept;
    ResponseStream& operator=(ResponseStream&& other) noexcept;
    ~ResponseStream() noexcept;

    [[nodiscard]] const Response& head() const;
    [[nodiscard]] boost::asio::awaitable<std::optional<std::string>> read_chunk();
    void close();

   private:
    struct Impl;
    explicit ResponseStream(std::shared_ptr<Impl> impl);
    std::shared_ptr<Impl> impl_;

    friend class HttpClient;
};

class HttpClient {
   public:
    struct Impl;

    explicit HttpClient(boost::asio::io_context& io, ClientConfig config = {});
    ~HttpClient() noexcept;

    HttpClient(const HttpClient&) = delete;
    HttpClient& operator=(const HttpClient&) = delete;
    HttpClient(HttpClient&& other) = delete;
    HttpClient& operator=(HttpClient&& other) = delete;

    [[nodiscard]] boost::asio::awaitable<Response> request(const Endpoint& endpoint, const Request& request,
                                                           const RequestOptions& options = {});
    [[nodiscard]] boost::asio::awaitable<ResponseStream> stream(const Endpoint& endpoint, const Request& request,
                                                                const RequestOptions& options = {});

    void close_all();
    [[nodiscard]] ClientStats stats() const;

   private:
    std::shared_ptr<Impl> impl_;
};

// Bind check used by `swarm create` before deployment starts.
[[nodiscard]] std::error_code probe_listen_port(const Endpoint& endpoint);

}  // namespace swarm::net
