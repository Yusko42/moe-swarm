#include "net/http_client.hpp"

#include <array>
#include <boost/asio/bind_cancellation_slot.hpp>
#include <boost/asio/buffer.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/redirect_error.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/asio/write.hpp>
#include <boost/beast/core/flat_buffer.hpp>
#include <boost/beast/core/tcp_stream.hpp>
#include <boost/beast/http.hpp>
#include <boost/system/system_error.hpp>
#include <chrono>
#include <cstdint>
#include <limits>
#include <memory>
#include <string>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "net/detail/async_semaphore.hpp"
#include "net/error.hpp"
#include "net/socket_options.hpp"

namespace swarm::net {
namespace {

namespace asio = boost::asio;
namespace beast = boost::beast;
namespace http = beast::http;
using tcp = asio::ip::tcp;

struct EffectiveTimeouts {
    std::chrono::milliseconds connect;
    std::chrono::milliseconds response;
};

[[nodiscard]] EffectiveTimeouts resolve_timeouts(const ClientConfig& config, const RequestOptions& options) {
    return {.connect = options.connect_timeout.value_or(config.connect_timeout),
            .response = options.response_timeout.value_or(config.response_timeout)};
}

struct CancelState {
    boost::asio::cancellation_signal signal;
    bool cancelled = false;
};

[[nodiscard]] std::shared_ptr<CancelState> make_cancel_state(const RequestOptions& options) {
    auto state = std::make_shared<CancelState>();
    auto slot = options.cancel;
    if (slot.is_connected()) {
        const std::weak_ptr<CancelState> weak = state;
        slot.assign([weak](boost::asio::cancellation_type type) {
            if (const auto locked = weak.lock()) {
                locked->cancelled = true;
                locked->signal.emit(type);
            }
        });
    }
    return state;
}

void throw_if_cancelled(const std::shared_ptr<CancelState>& state) {
    if (state->cancelled) {
        throw std::system_error(make_error_code(NetErrc::cancelled));
    }
}

struct Connection {
    explicit Connection(asio::io_context& io) : stream(io.get_executor()), idle_timer(io) {}

    void close() {
        boost::system::error_code ec;
        stream.socket().shutdown(tcp::socket::shutdown_both, ec);
        stream.socket().close(ec);
    }

    beast::tcp_stream stream;
    beast::flat_buffer buffer;
    asio::steady_timer idle_timer;
    std::string host;
    std::uint16_t port = 0;
    std::string key;
    bool idle = false;
};

[[nodiscard]] int dscp_for(ServiceClass service) {
    switch (service) {
        case ServiceClass::control:
            return 48;  // CS6
        case ServiceClass::interactive:
            return 46;  // EF
        case ServiceClass::bulk:
            return 0;
    }
    return 0;
}

[[nodiscard]] std::string make_key(const Endpoint& endpoint, ServiceClass service) {
    return endpoint.host + ":" + std::to_string(endpoint.port) + ":" + std::to_string(static_cast<int>(service));
}

[[nodiscard]] std::string request_target(const Request& request) {
    if (!request.target.empty()) {
        return request.target;
    }
    if (request.path.empty()) {
        throw std::invalid_argument("HTTP client request has no target");
    }
    std::string target = request.path;
    if (!request.query.empty()) {
        target.push_back('?');
        target.append(request.query);
    }
    return target;
}

[[nodiscard]] http::request<http::string_body> make_http_request(const Endpoint& endpoint, const Request& request,
                                                                 const RequestOptions& options) {
    http::request<http::string_body> message;
    switch (request.method) {
        case HttpMethod::Get:
            message.method(http::verb::get);
            break;
        case HttpMethod::Post:
            message.method(http::verb::post);
            break;
        case HttpMethod::Other:
            throw std::invalid_argument("HTTP client supports GET and POST only");
    }
    message.target(request_target(request));
    message.version(11);
    message.set(http::field::host, endpoint.host + ":" + std::to_string(endpoint.port));
    for (const auto& [name, value] : request.headers.items()) {
        message.set(name, value);
    }
    message.body() = request.body;
    message.keep_alive(options.keep_alive);
    message.prepare_payload();
    return message;
}

[[nodiscard]] Response make_response(const http::response<http::string_body>& message) {
    Response response;
    response.status = static_cast<std::uint16_t>(message.result_int());
    for (const auto& field : message.base()) {
        response.headers.add(field.name_string(), field.value());
    }
    response.body = message.body();
    return response;
}

[[nodiscard]] Response make_head(const http::response<http::buffer_body>& message) {
    Response response;
    response.status = static_cast<std::uint16_t>(message.result_int());
    for (const auto& field : message.base()) {
        response.headers.add(field.name_string(), field.value());
    }
    return response;
}

[[noreturn]] void throw_net(const boost::system::error_code& ec) {
    throw std::system_error(from_boost(ec), "net client");
}

// Reads response headers until a final (non-1xx) response arrives. Each interim
// response needs a fresh parser; Beast treats a 1xx head as a complete message.
template <class Body>
[[nodiscard]] boost::asio::awaitable<std::shared_ptr<http::response_parser<Body>>> read_final_head(
    beast::tcp_stream& stream, beast::flat_buffer& buffer, std::chrono::milliseconds timeout, std::uint64_t body_limit,
    const std::shared_ptr<CancelState>& cancel) {
    constexpr int kMaxInterimResponses = 8;
    for (int attempt = 0; attempt < kMaxInterimResponses; ++attempt) {
        throw_if_cancelled(cancel);

        auto parser = std::make_shared<http::response_parser<Body>>();
        parser->body_limit(body_limit);
        stream.expires_after(timeout);

        boost::system::error_code ec;
        co_await http::async_read_header(
            stream, buffer, *parser,
            asio::bind_cancellation_slot(cancel->signal.slot(), asio::redirect_error(asio::use_awaitable, ec)));
        if (ec) {
            throw_net(ec);
        }

        const auto status = static_cast<std::uint16_t>(parser->get().result_int());
        if (status == 101U) {
            throw std::system_error(make_error_code(NetErrc::unsupported_version));
        }
        if (status >= 100U && status < 200U) {
            continue;
        }
        co_return parser;
    }
    throw std::system_error(make_error_code(NetErrc::malformed_message));
}

}  // namespace

struct HttpClient::Impl : std::enable_shared_from_this<HttpClient::Impl> {
    Impl(asio::io_context& io_context, ClientConfig client_config) : io(io_context), config(client_config) {}

    boost::asio::awaitable<std::shared_ptr<Connection>> acquire(const Endpoint& endpoint, const RequestOptions& options,
                                                                const EffectiveTimeouts& timeouts,
                                                                const std::shared_ptr<CancelState>& cancel);
    boost::asio::awaitable<std::shared_ptr<Connection>> connect(const Endpoint& endpoint, const RequestOptions& options,
                                                                std::chrono::milliseconds connect_timeout,
                                                                const std::shared_ptr<CancelState>& cancel);
    boost::asio::awaitable<void> send_request(const std::shared_ptr<Connection>& connection,
                                              const http::request<http::string_body>& request,
                                              std::chrono::milliseconds response_timeout,
                                              const std::shared_ptr<CancelState>& cancel);

    void release(const std::shared_ptr<Connection>& connection, bool reusable);
    void expire_idle(const std::shared_ptr<Connection>& connection);
    void close_connection(const std::shared_ptr<Connection>& connection);
    void close_all();

    asio::io_context& io;
    ClientConfig config;
    bool closing = false;
    std::unordered_map<std::string, std::vector<std::shared_ptr<Connection>>> idle;
    std::unordered_map<std::string, std::shared_ptr<detail::AsyncSemaphore>> semaphores;
    std::unordered_set<std::shared_ptr<Connection>> connections;
    ClientStats stats;
};

struct ResponseStream::Impl {
    // NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
    Impl(std::shared_ptr<HttpClient::Impl> client_impl, std::shared_ptr<Connection> connection,
         std::shared_ptr<http::response_parser<http::buffer_body>> parser, std::shared_ptr<CancelState> cancel_state)
        : client(std::move(client_impl)),
          conn(std::move(connection)),
          response_parser(std::move(parser)),
          cancel(std::move(cancel_state)) {
        head = make_head(response_parser->get());
    }

    void close() {
        if (done) {
            return;
        }
        done = true;
        client->release(conn, false);
    }

    std::shared_ptr<HttpClient::Impl> client;
    std::shared_ptr<Connection> conn;
    std::shared_ptr<http::response_parser<http::buffer_body>> response_parser;
    std::shared_ptr<CancelState> cancel;
    Response head;
    bool done = false;
};

boost::asio::awaitable<std::shared_ptr<Connection>> HttpClient::Impl::connect(
    const Endpoint& endpoint, const RequestOptions& options, std::chrono::milliseconds connect_timeout,
    const std::shared_ptr<CancelState>& cancel) {
    throw_if_cancelled(cancel);

    boost::system::error_code ec;
    const auto address = asio::ip::make_address(endpoint.host, ec);
    if (ec || !address.is_v4()) {
        throw std::invalid_argument("HTTP client requires an IPv4 endpoint");
    }

    auto connection = std::make_shared<Connection>(io);
    connection->host = endpoint.host;
    connection->port = endpoint.port;
    connection->key = make_key(endpoint, options.service);

    connection->stream.expires_after(connect_timeout);
    const tcp::endpoint remote{address.to_v4(), endpoint.port};
    co_await connection->stream.async_connect(
        remote, asio::bind_cancellation_slot(cancel->signal.slot(), asio::redirect_error(asio::use_awaitable, ec)));
    if (ec) {
        throw_net(ec);
    }
    set_tcp_nodelay(connection->stream.socket());
    set_dscp(connection->stream.socket(), dscp_for(options.service));
    connections.insert(connection);
    stats.active_connections = connections.size();
    co_return connection;
}

boost::asio::awaitable<std::shared_ptr<Connection>> HttpClient::Impl::acquire(
    const Endpoint& endpoint, const RequestOptions& options, const EffectiveTimeouts& timeouts,
    const std::shared_ptr<CancelState>& cancel) {
    if (closing) {
        throw std::system_error(make_error_code(NetErrc::cancelled));
    }
    throw_if_cancelled(cancel);

    const auto key = make_key(endpoint, options.service);
    auto& semaphore = semaphores[key];
    if (!semaphore) {
        semaphore = std::make_shared<detail::AsyncSemaphore>(io, config.max_connections_per_endpoint);
    }
    if (!co_await semaphore->acquire()) {
        throw std::system_error(make_error_code(NetErrc::cancelled));
    }
    if (cancel->cancelled) {
        semaphore->release();
        throw std::system_error(make_error_code(NetErrc::cancelled));
    }

    auto& list = idle[key];
    while (!list.empty()) {
        auto connection = list.back();
        list.pop_back();
        connection->idle = false;
        connection->idle_timer.cancel();
        if (connection->stream.socket().is_open()) {
            co_return connection;
        }
        close_connection(connection);
    }

    try {
        co_return co_await connect(endpoint, options, timeouts.connect, cancel);
    } catch (...) {
        semaphore->release();
        throw;
    }
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
boost::asio::awaitable<void> HttpClient::Impl::send_request(const std::shared_ptr<Connection>& connection,
                                                            const http::request<http::string_body>& request,
                                                            std::chrono::milliseconds response_timeout,
                                                            const std::shared_ptr<CancelState>& cancel) {
    throw_if_cancelled(cancel);

    connection->stream.expires_after(response_timeout);
    boost::system::error_code ec;
    co_await http::async_write(
        connection->stream, request,
        asio::bind_cancellation_slot(cancel->signal.slot(), asio::redirect_error(asio::use_awaitable, ec)));
    if (ec) {
        throw_net(ec);
    }
    stats.bytes_written += request.payload_size().value_or(0);
}

void HttpClient::Impl::release(const std::shared_ptr<Connection>& connection, bool reusable) {
    const auto key = connection->key;
    const auto semaphore = semaphores[key];
    if (closing || !reusable || !connection->stream.socket().is_open()) {
        close_connection(connection);
        if (semaphore) {
            semaphore->release();
        }
        return;
    }

    connection->idle = true;
    auto& list = idle[key];
    list.push_back(connection);
    while (list.size() > config.max_idle_per_endpoint) {
        auto stale = list.front();
        list.erase(list.begin());
        stale->idle = false;
        close_connection(stale);
    }
    if (semaphore) {
        semaphore->release();
    }

    connection->idle_timer.expires_after(config.keep_alive_idle);
    asio::co_spawn(
        io,
        [weak = weak_from_this(), connection]() -> asio::awaitable<void> {
            boost::system::error_code ec;
            co_await connection->idle_timer.async_wait(asio::redirect_error(asio::use_awaitable, ec));
            if (!ec) {
                if (const auto self = weak.lock()) {
                    self->expire_idle(connection);
                }
            }
        },
        asio::detached);
}

void HttpClient::Impl::expire_idle(const std::shared_ptr<Connection>& connection) {
    if (!connection->idle) {
        return;
    }
    auto it = idle.find(connection->key);
    if (it != idle.end()) {
        std::erase(it->second, connection);
    }
    connection->idle = false;
    close_connection(connection);
}

void HttpClient::Impl::close_connection(const std::shared_ptr<Connection>& connection) {
    connection->idle = false;
    connection->idle_timer.cancel();
    connection->close();
    connections.erase(connection);
    stats.active_connections = connections.size();
}

void HttpClient::Impl::close_all() {
    closing = true;
    for (auto& [key, semaphore] : semaphores) {
        (void)key;
        semaphore->close();
    }
    for (const auto& connection : connections) {
        connection->idle_timer.cancel();
        connection->close();
    }
    connections.clear();
    idle.clear();
    stats.active_connections = 0;
}

ResponseStream::ResponseStream(std::shared_ptr<Impl> impl) : impl_(std::move(impl)) {}
ResponseStream::ResponseStream(ResponseStream&& other) noexcept = default;
ResponseStream& ResponseStream::operator=(ResponseStream&& other) noexcept = default;
ResponseStream::~ResponseStream() noexcept {
    try {
        if (impl_) {
            impl_->close();
        }
    } catch (...) {
        (void)0;
    }
}

const Response& ResponseStream::head() const { return impl_->head; }

boost::asio::awaitable<std::optional<std::string>> ResponseStream::read_chunk() {
    if (impl_->done) {
        co_return std::nullopt;
    }
    if (impl_->cancel->cancelled) {
        impl_->done = true;
        impl_->client->release(impl_->conn, false);
        throw std::system_error(make_error_code(NetErrc::cancelled));
    }
    if (impl_->response_parser->is_done()) {
        impl_->done = true;
        impl_->client->release(impl_->conn, false);
        co_return std::nullopt;
    }

    std::array<char, 8192> buffer{};
    while (true) {
        impl_->response_parser->get().body().data = buffer.data();
        impl_->response_parser->get().body().size = buffer.size();
        impl_->conn->stream.expires_after(impl_->client->config.idle_timeout);

        boost::system::error_code ec;
        co_await http::async_read_some(
            impl_->conn->stream, impl_->conn->buffer, *impl_->response_parser,
            asio::bind_cancellation_slot(impl_->cancel->signal.slot(), asio::redirect_error(asio::use_awaitable, ec)));

        const auto produced = buffer.size() - impl_->response_parser->get().body().size;
        impl_->client->stats.bytes_read += produced;
        if (ec) {
            impl_->done = true;
            impl_->client->release(impl_->conn, false);
            if (ec == http::error::end_of_stream || ec == asio::error::eof) {
                co_return std::nullopt;
            }
            if (impl_->cancel->cancelled) {
                throw std::system_error(make_error_code(NetErrc::cancelled));
            }
            throw_net(ec);
        }
        if (impl_->response_parser->is_done()) {
            impl_->done = true;
            impl_->client->release(impl_->conn, false);
        }
        if (produced > 0) {
            co_return std::string(buffer.data(), produced);
        }
        if (impl_->done) {
            co_return std::nullopt;
        }
    }
}

void ResponseStream::close() {
    if (impl_) {
        impl_->close();
    }
}

HttpClient::HttpClient(asio::io_context& io, ClientConfig config) : impl_(std::make_shared<Impl>(io, config)) {}

HttpClient::~HttpClient() noexcept {
    try {
        if (impl_) {
            impl_->close_all();
        }
    } catch (...) {
        (void)0;
    }
}

boost::asio::awaitable<Response> HttpClient::request(const Endpoint& endpoint, const Request& request,
                                                     const RequestOptions& options) {
    auto message = make_http_request(endpoint, request, options);
    const auto timeouts = resolve_timeouts(impl_->config, options);
    const auto cancel = make_cancel_state(options);
    auto connection = co_await impl_->acquire(endpoint, options, timeouts, cancel);
    try {
        co_await impl_->send_request(connection, message, timeouts.response, cancel);
        auto parser = co_await read_final_head<http::string_body>(
            connection->stream, connection->buffer, timeouts.response, impl_->config.max_body_bytes, cancel);
        throw_if_cancelled(cancel);
        connection->stream.expires_after(timeouts.response);
        boost::system::error_code ec;
        co_await http::async_read(
            connection->stream, connection->buffer, *parser,
            asio::bind_cancellation_slot(cancel->signal.slot(), asio::redirect_error(asio::use_awaitable, ec)));
        if (ec) {
            throw_net(ec);
        }
        ++impl_->stats.requests;
        impl_->stats.bytes_read += parser->get().payload_size().value_or(0);
        auto response = make_response(parser->get());
        impl_->release(connection, parser->get().keep_alive() && options.keep_alive);
        co_return response;
    } catch (const std::system_error& error) {
        ++impl_->stats.failures;
        if (error.code() == make_error_code(NetErrc::timeout)) {
            ++impl_->stats.timeouts;
        }
        impl_->release(connection, false);
        throw;
    } catch (...) {
        ++impl_->stats.failures;
        impl_->release(connection, false);
        throw;
    }
}

boost::asio::awaitable<ResponseStream> HttpClient::stream(const Endpoint& endpoint, const Request& request,
                                                          const RequestOptions& options) {
    auto message = make_http_request(endpoint, request, options);
    const auto timeouts = resolve_timeouts(impl_->config, options);
    const auto cancel = make_cancel_state(options);
    auto connection = co_await impl_->acquire(endpoint, options, timeouts, cancel);
    try {
        co_await impl_->send_request(connection, message, timeouts.response, cancel);
        auto parser =
            co_await read_final_head<http::buffer_body>(connection->stream, connection->buffer, timeouts.response,
                                                        std::numeric_limits<std::uint64_t>::max(), cancel);
        ++impl_->stats.requests;
        auto stream_impl = std::make_shared<ResponseStream::Impl>(impl_, connection, std::move(parser), cancel);
        co_return ResponseStream{std::move(stream_impl)};
    } catch (const std::system_error& error) {
        ++impl_->stats.failures;
        if (error.code() == make_error_code(NetErrc::timeout)) {
            ++impl_->stats.timeouts;
        }
        impl_->release(connection, false);
        throw;
    } catch (...) {
        ++impl_->stats.failures;
        impl_->release(connection, false);
        throw;
    }
}

void HttpClient::close_all() { impl_->close_all(); }

ClientStats HttpClient::stats() const { return impl_->stats; }

std::error_code probe_listen_port(const Endpoint& endpoint) {
    asio::io_context io;
    tcp::acceptor acceptor{io};
    boost::system::error_code ec;
    const auto address = asio::ip::make_address(endpoint.host, ec);
    if (ec || !address.is_v4()) {
        return make_error_code(NetErrc::invalid_argument);
    }
    acceptor.open(tcp::v4(), ec);
    if (ec) {
        return from_boost(ec);
    }
#ifdef _WIN32
    if (const auto option = set_exclusive_address_use(acceptor, true); option) {
        return option;
    }
#else
    if (const auto option = set_reuse_address(acceptor, true); option) {
        return option;
    }
#endif
    acceptor.bind(tcp::endpoint{address.to_v4(), endpoint.port}, ec);
    if (ec) {
        return from_boost(ec);
    }
    acceptor.listen(1, ec);
    acceptor.close();
    return ec ? from_boost(ec) : std::error_code{};
}

}  // namespace swarm::net
