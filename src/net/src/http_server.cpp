#include "net/http_server.hpp"

#include <algorithm>
#include <array>
#include <boost/algorithm/string/predicate.hpp>
#include <boost/asio/buffer.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/redirect_error.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/asio/write.hpp>
#include <boost/beast/core/flat_buffer.hpp>
#include <boost/beast/core/tcp_stream.hpp>
#include <boost/beast/http.hpp>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <memory>
#include <stdexcept>
#include <string>
#include <system_error>
#include <unordered_set>
#include <utility>
#include <vector>

#include "net/error.hpp"
#include "net/socket_options.hpp"

namespace swarm::net {
namespace {

namespace asio = boost::asio;
namespace beast = boost::beast;
namespace http = beast::http;
using tcp = asio::ip::tcp;

constexpr std::string_view kProtocolErrorBody = R"({"error":{"code":"protocol_error"}})";

[[nodiscard]] std::string_view reason_phrase(std::uint16_t status) {
    switch (status) {
        case 100:
            return "Continue";
        case 200:
            return "OK";
        case 201:
            return "Created";
        case 202:
            return "Accepted";
        case 204:
            return "No Content";
        case 400:
            return "Bad Request";
        case 404:
            return "Not Found";
        case 405:
            return "Method Not Allowed";
        case 408:
            return "Request Timeout";
        case 413:
            return "Payload Too Large";
        case 415:
            return "Unsupported Media Type";
        case 417:
            return "Expectation Failed";
        case 429:
            return "Too Many Requests";
        case 431:
            return "Request Header Fields Too Large";
        case 500:
            return "Internal Server Error";
        case 503:
            return "Service Unavailable";
        case 505:
            return "HTTP Version Not Supported";
        default:
            return "Unknown";
    }
}

[[nodiscard]] bool is_connection_header(std::string_view name) {
    return boost::algorithm::iequals(name, "content-length") || boost::algorithm::iequals(name, "transfer-encoding") ||
           boost::algorithm::iequals(name, "connection");
}

[[nodiscard]] std::string build_head(std::uint16_t status, const Headers& headers, bool chunked, bool keep_alive,
                                     std::size_t content_length, bool include_content_length) {
    std::string head;
    head.reserve(256);
    head.append("HTTP/1.1 ");
    head.append(std::to_string(status));
    head.push_back(' ');
    head.append(reason_phrase(status));
    head.append("\r\n");

    for (const auto& [name, value] : headers.items()) {
        if (is_connection_header(name)) {
            continue;
        }
        head.append(name);
        head.append(": ");
        head.append(value);
        head.append("\r\n");
    }
    if (chunked) {
        head.append("Transfer-Encoding: chunked\r\n");
    } else if (include_content_length) {
        head.append("Content-Length: ");
        head.append(std::to_string(content_length));
        head.append("\r\n");
    }
    head.append(keep_alive ? "Connection: keep-alive\r\n" : "Connection: close\r\n");
    head.append("\r\n");
    return head;
}

[[nodiscard]] std::string chunk_frame(std::string_view data) {
    std::array<char, 32> size_buffer{};
    const auto result = std::to_chars(size_buffer.data(), size_buffer.data() + size_buffer.size(), data.size(), 16);
    std::string frame;
    frame.reserve(static_cast<std::size_t>(result.ptr - size_buffer.data()) + data.size() + 4);
    frame.append(size_buffer.data(), result.ptr);
    frame.append("\r\n");
    frame.append(data);
    frame.append("\r\n");
    return frame;
}

[[nodiscard]] std::string join_methods(const std::vector<HttpMethod>& methods) {
    std::string result;
    for (const auto method : methods) {
        if (!result.empty()) {
            result.append(", ");
        }
        result.append(to_string(method));
    }
    return result;
}

// Returns the status to report for a failed header read, or 0 when the error
// should end the session silently (client disconnect, shutdown, ...).
[[nodiscard]] std::uint16_t header_read_error_status(const boost::system::error_code& error) {
    if (error == http::error::header_limit) {
        return 431;
    }
    if (error == http::error::body_limit) {
        return 413;
    }
    if (error == asio::error::eof || error == asio::error::operation_aborted || error == asio::error::not_connected) {
        return 0;
    }
    return 408;
}

// Returns the status to report for a failed body read, or 0 when the error
// should end the session silently (client disconnect, shutdown, ...).
[[nodiscard]] std::uint16_t body_read_error_status(const boost::system::error_code& error) {
    if (error == http::error::body_limit) {
        return 413;
    }
    if (error == asio::error::eof || error == asio::error::operation_aborted) {
        return 0;
    }
    return 400;
}

}  // namespace

struct HttpServer::Impl : std::enable_shared_from_this<HttpServer::Impl> {
    Impl(asio::io_context& io_context, ServerConfig server_config)
        : io(io_context), config(std::move(server_config)), acceptor(io_context) {}

    boost::asio::awaitable<void> accept_loop();
    boost::asio::awaitable<void> reject_socket(tcp::socket& socket) const;

    asio::io_context& io;
    ServerConfig config;
    Router router;
    std::vector<RouteHandler> handlers;
    tcp::acceptor acceptor;
    std::unordered_set<std::shared_ptr<Session>> sessions;
    ServerStats stats;
    bool stopping = false;
};

class Session : public std::enable_shared_from_this<Session> {
   public:
    // NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
    Session(std::shared_ptr<HttpServer::Impl> server, tcp::socket socket, Endpoint remote)
        : server_(std::move(server)), stream_(std::move(socket)), remote_(std::move(remote)) {}

    boost::asio::awaitable<void> run();

    void begin_shutdown();
    void force_close();
    bool begin_sse();
    void end_sse();
    void set_active_sse(std::shared_ptr<SseStream> stream);

    boost::asio::awaitable<void> send_response(Response response, bool keep_alive);
    boost::asio::awaitable<void> send_head(std::uint16_t status, const Headers& headers, bool chunked, bool keep_alive,
                                           std::size_t content_length, bool include_content_length);
    boost::asio::awaitable<void> write_chunk(std::string_view data);
    boost::asio::awaitable<void> write_raw(std::string_view data);

   private:
    boost::asio::awaitable<bool> serve();
    boost::asio::awaitable<bool> read_request(Request& request, bool first_request, bool& keep_alive);
    boost::asio::awaitable<bool> handle_request(Request request, bool keep_alive);
    boost::asio::awaitable<void> send_error(std::uint16_t status, std::string body, bool keep_alive,
                                            const Headers& headers = {});
    void start_sse_watcher(const std::shared_ptr<SseStream>& stream);

    std::shared_ptr<HttpServer::Impl> server_;
    beast::tcp_stream stream_;
    beast::flat_buffer buffer_;
    Endpoint remote_;
    std::shared_ptr<SseStream> active_sse_;
    bool sse_slot_ = false;
    bool shutting_down_ = false;
    bool in_request_ = false;

    friend class ResponseWriter;
};

struct ResponseWriter::Impl {
    std::shared_ptr<Session> session;
    bool keep_alive = false;
    bool sent = false;
    bool chunked = false;
    bool finished = false;
    std::shared_ptr<SseStream> sse;
};

ResponseWriter::ResponseWriter(std::shared_ptr<Impl> impl) : impl_(std::move(impl)) {}

boost::asio::awaitable<void> ResponseWriter::send(Response response) {
    if (impl_->sent) {
        throw std::logic_error("ResponseWriter::send called twice");
    }
    impl_->sent = true;
    co_await impl_->session->send_response(std::move(response), impl_->keep_alive);
}

boost::asio::awaitable<void> ResponseWriter::start_chunked(std::uint16_t status, Headers headers) {
    if (impl_->sent) {
        throw std::logic_error("ResponseWriter already started");
    }
    impl_->sent = true;
    impl_->chunked = true;
    co_await impl_->session->send_head(status, headers, true, impl_->keep_alive, 0, false);
}

boost::asio::awaitable<void> ResponseWriter::write_chunk(std::string_view data) {
    if (!impl_->chunked || impl_->finished) {
        throw std::logic_error("ResponseWriter is not in chunked mode");
    }
    co_await impl_->session->write_chunk(data);
}

boost::asio::awaitable<void> ResponseWriter::end_chunked() {
    if (!impl_->chunked || impl_->finished) {
        co_return;
    }
    impl_->finished = true;
    co_await impl_->session->write_raw("0\r\n\r\n");
}

boost::asio::awaitable<std::shared_ptr<SseStream>> ResponseWriter::start_sse(SseOptions options) {
    if (impl_->sent) {
        throw std::logic_error("ResponseWriter already started");
    }
    if (!impl_->session->begin_sse()) {
        throw std::system_error(make_error_code(NetErrc::too_many_connections));
    }

    try {
        impl_->sent = true;
        impl_->chunked = true;
        Headers headers;
        headers.set("Content-Type", "text/event-stream; charset=utf-8");
        headers.set("Cache-Control", "no-cache, no-transform");
        headers.set("X-Accel-Buffering", "no");
        co_await impl_->session->send_head(200, headers, true, true, 0, false);

        const auto session = impl_->session;
        const std::weak_ptr<Session> weak_session = session;
        SseStream::Transport transport{
            .write = [weak_session](std::string_view frame) -> boost::asio::awaitable<void> {
                const auto locked = weak_session.lock();
                if (!locked) {
                    throw std::system_error(make_error_code(NetErrc::stream_closed));
                }
                co_await locked->write_chunk(frame);
            },
            .raw_write = [weak_session](std::string_view frame) -> boost::asio::awaitable<void> {
                const auto locked = weak_session.lock();
                if (!locked) {
                    throw std::system_error(make_error_code(NetErrc::stream_closed));
                }
                co_await locked->write_raw(frame);
            },
            .abort =
                [weak_session] {
                    if (const auto locked = weak_session.lock()) {
                        locked->force_close();
                    }
                }};
        auto stream = SseStream::create(session->server_->io, std::move(options), std::move(transport));
        impl_->sse = stream;
        impl_->session->set_active_sse(stream);
        impl_->session->start_sse_watcher(stream);
        co_return stream;
    } catch (...) {
        if (impl_->sse) {
            impl_->sse->abort();
            impl_->sse.reset();
        }
        impl_->session->end_sse();
        throw;
    }
}

void ResponseWriter::abort() { impl_->session->force_close(); }

bool ResponseWriter::headers_sent() const { return impl_->sent; }

HttpServer::HttpServer(asio::io_context& io, ServerConfig config)
    : impl_(std::make_shared<Impl>(io, std::move(config))) {}

HttpServer::~HttpServer() noexcept {
    try {
        if (impl_) {
            impl_->stopping = true;
            boost::system::error_code ec;
            impl_->acceptor.close(ec);
            for (const auto& session : impl_->sessions) {
                session->force_close();
            }
        }
    } catch (...) {
        (void)0;
    }
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
RouteId HttpServer::get(std::string_view pattern, RouteHandler handler) {
    return route(HttpMethod::Get, pattern, std::move(handler));
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
RouteId HttpServer::post(std::string_view pattern, RouteHandler handler) {
    return route(HttpMethod::Post, pattern, std::move(handler));
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
RouteId HttpServer::route(HttpMethod method, std::string_view pattern, RouteHandler handler) {
    const auto id = impl_->router.add(method, pattern);
    if (impl_->handlers.size() <= id) {
        impl_->handlers.resize(static_cast<std::size_t>(id) + 1);
    }
    impl_->handlers[id] = std::move(handler);
    return id;
}

void HttpServer::bind() {
    boost::system::error_code ec;
    const auto address = asio::ip::make_address(impl_->config.bind.host, ec);
    if (ec) {
        throw std::system_error(from_boost(ec), "invalid bind address");
    }
    if (!address.is_v4()) {
        throw std::invalid_argument("HttpServer supports IPv4 only");
    }

    impl_->acceptor.open(tcp::v4(), ec);
    if (ec) {
        throw std::system_error(from_boost(ec), "open acceptor");
    }

#ifdef _WIN32
    if (const auto option = set_exclusive_address_use(impl_->acceptor, true); option) {
        throw std::system_error(option, "exclusive address use");
    }
#else
    if (const auto option = set_reuse_address(impl_->acceptor, true); option) {
        throw std::system_error(option, "reuse address");
    }
#endif

    const tcp::endpoint endpoint{address.to_v4(), impl_->config.bind.port};
    impl_->acceptor.bind(endpoint, ec);
    if (ec) {
        throw std::system_error(from_boost(ec), "bind acceptor");
    }
    impl_->acceptor.listen(static_cast<int>(impl_->config.max_connections), ec);
    if (ec) {
        throw std::system_error(from_boost(ec), "listen acceptor");
    }
}

void HttpServer::start() {
    asio::co_spawn(
        impl_->io, [impl = impl_]() -> asio::awaitable<void> { co_await impl->accept_loop(); }, asio::detached);
}

boost::asio::awaitable<void> HttpServer::stop() {
    if (impl_->stopping) {
        co_return;
    }
    impl_->stopping = true;
    boost::system::error_code ec;
    impl_->acceptor.close(ec);

    for (const auto& session : impl_->sessions) {
        session->begin_shutdown();
    }

    const auto deadline = std::chrono::steady_clock::now() + impl_->config.shutdown_drain;
    asio::steady_timer timer{impl_->io};
    while (!impl_->sessions.empty() && std::chrono::steady_clock::now() < deadline) {
        timer.expires_after(std::chrono::milliseconds{10});
        co_await timer.async_wait(asio::redirect_error(asio::use_awaitable, ec));
    }

    for (const auto& session : impl_->sessions) {
        session->force_close();
    }
}

Endpoint HttpServer::local_endpoint() const {
    boost::system::error_code ec;
    const auto endpoint = impl_->acceptor.local_endpoint(ec);
    if (ec) {
        return {};
    }
    return Endpoint{endpoint.address().to_string(), endpoint.port()};
}

ServerStats HttpServer::stats() const { return impl_->stats; }

boost::asio::awaitable<void> HttpServer::Impl::accept_loop() {
    while (!stopping && acceptor.is_open()) {
        boost::system::error_code ec;
        auto socket = co_await acceptor.async_accept(asio::redirect_error(asio::use_awaitable, ec));
        if (ec) {
            if (stopping || ec == asio::error::operation_aborted) {
                co_return;
            }
            continue;
        }

        if (sessions.size() >= config.max_connections) {
            ++stats.rejected;
            co_await reject_socket(socket);
            continue;
        }

        const auto remote_endpoint = socket.remote_endpoint(ec);
        const Endpoint remote{remote_endpoint.address().to_string(), remote_endpoint.port()};
        auto session = std::make_shared<Session>(shared_from_this(), std::move(socket), remote);
        sessions.insert(session);
        ++stats.accepted;
        stats.active_connections = sessions.size();
        asio::co_spawn(io, session->run(), [impl = shared_from_this(), session](const std::exception_ptr& error) {
            (void)error;
            impl->sessions.erase(session);
            impl->stats.active_connections = impl->sessions.size();
        });
    }
}

boost::asio::awaitable<void> HttpServer::Impl::reject_socket(tcp::socket& socket) const {
    beast::tcp_stream stream{std::move(socket)};
    stream.expires_after(config.write_timeout);
    const auto body = std::string{kProtocolErrorBody};
    const auto head = build_head(503, Headers{}, false, false, body.size(), true);
    boost::system::error_code ec;
    co_await asio::async_write(stream, asio::buffer(head), asio::redirect_error(asio::use_awaitable, ec));
    if (!ec) {
        co_await asio::async_write(stream, asio::buffer(body), asio::redirect_error(asio::use_awaitable, ec));
    }
    boost::system::error_code close_ec;
    stream.socket().shutdown(tcp::socket::shutdown_both, close_ec);
    stream.socket().close(close_ec);
}

boost::asio::awaitable<void> Session::run() {
    try {
        co_await serve();
    } catch (...) {
        // A client disconnect or a write timeout ends the session.
        (void)0;
    }
    force_close();
}

boost::asio::awaitable<bool> Session::serve() {
    bool keep_alive = true;
    std::size_t served = 0;
    while (keep_alive && !server_->stopping && !shutting_down_ &&
           served < server_->config.max_requests_per_connection) {
        Request request;
        bool request_keep_alive = false;
        const bool read = co_await read_request(request, served == 0, request_keep_alive);
        if (!read) {
            in_request_ = false;
            co_return false;
        }
        in_request_ = true;
        ++served;
        ++server_->stats.requests;
        keep_alive = co_await handle_request(std::move(request), request_keep_alive);
        in_request_ = false;
    }
    co_return keep_alive;
}

boost::asio::awaitable<bool> Session::read_request(Request& request, bool first_request, bool& keep_alive) {
    http::request_parser<http::string_body> parser;
    parser.header_limit(server_->config.max_header_bytes);
    parser.body_limit(server_->config.max_body_bytes);

    stream_.expires_after(first_request ? server_->config.header_timeout : server_->config.keep_alive_idle);
    boost::system::error_code ec;
    co_await http::async_read_header(stream_, buffer_, parser, asio::redirect_error(asio::use_awaitable, ec));
    if (ec) {
        if (const auto status = header_read_error_status(ec); status != 0) {
            co_await send_error(status, std::string{kProtocolErrorBody}, false);
        }
        co_return false;
    }

    auto& message = parser.get();
    if (std::distance(message.base().begin(), message.base().end()) >
        static_cast<std::ptrdiff_t>(server_->config.max_header_count)) {
        co_await send_error(431, std::string{kProtocolErrorBody}, false);
        co_return false;
    }
    if (message.version() == 11 && message.count(http::field::host) == 0U) {
        co_await send_error(400, std::string{kProtocolErrorBody}, false);
        co_return false;
    }
    if (message.count(http::field::transfer_encoding) != 0U && message.count(http::field::content_length) != 0U) {
        co_await send_error(400, std::string{kProtocolErrorBody}, false);
        co_return false;
    }
    if (message.version() != 11 && message.version() != 10) {
        co_await send_error(505, std::string{kProtocolErrorBody}, false);
        co_return false;
    }
    if (message.count(http::field::expect) != 0U) {
        if (!boost::algorithm::iequals(message[http::field::expect], "100-continue")) {
            co_await send_error(417, std::string{kProtocolErrorBody}, false);
            co_return false;
        }
        co_await write_raw("HTTP/1.1 100 Continue\r\n\r\n");
    }

    stream_.expires_after(server_->config.body_timeout);
    co_await http::async_read(stream_, buffer_, parser, asio::redirect_error(asio::use_awaitable, ec));
    if (ec) {
        if (const auto status = body_read_error_status(ec); status != 0) {
            co_await send_error(status, std::string{kProtocolErrorBody}, false);
        }
        co_return false;
    }

    keep_alive = message.keep_alive() && !server_->stopping && !shutting_down_;

    const std::string target{message.target()};
    if (target.empty() || target.front() != '/') {
        co_await send_error(400, std::string{kProtocolErrorBody}, false);
        co_return false;
    }
    const auto question = target.find('?');
    const auto raw_path = question == std::string::npos ? target : target.substr(0, question);
    auto decoded = percent_decode_path(raw_path);
    if (!decoded.has_value()) {
        co_await send_error(400, std::string{kProtocolErrorBody}, false);
        co_return false;
    }

    request.method = parse_http_method(message.method_string()).value_or(HttpMethod::Other);
    request.target = target;
    request.path = std::move(*decoded);
    request.query = question == std::string::npos ? "" : target.substr(question + 1);
    for (const auto& field : message.base()) {
        request.headers.add(field.name_string(), field.value());
    }
    request.body = std::move(message.body());
    request.remote = remote_;

    const auto payload = message.payload_size().value_or(0);
    server_->stats.bytes_read += payload;
    co_return true;
}

boost::asio::awaitable<bool> Session::handle_request(Request request, bool keep_alive) {
    auto match = server_->router.match(request.method, request.path);
    if (!match.has_value()) {
        const auto allowed = server_->router.allowed_methods(request.path);
        if (!allowed.empty()) {
            Headers headers;
            headers.set("Allow", join_methods(allowed));
            co_await send_error(405, std::string{kProtocolErrorBody}, false, headers);
        } else {
            co_await send_error(404, std::string{kProtocolErrorBody}, false);
        }
        co_return false;
    }

    if (match->id >= server_->handlers.size() || !server_->handlers[match->id]) {
        co_await send_error(500, std::string{kProtocolErrorBody}, false);
        co_return false;
    }

    request.params = std::move(match->params);
    auto writer_impl = std::make_shared<ResponseWriter::Impl>();
    writer_impl->session = shared_from_this();
    writer_impl->keep_alive = keep_alive;
    ResponseWriter writer{writer_impl};

    bool handler_failed = false;
    try {
        co_await server_->handlers[match->id](request, writer);
    } catch (...) {
        handler_failed = true;
    }

    if (handler_failed) {
        if (!writer_impl->sent) {
            co_await send_error(500, std::string{kProtocolErrorBody}, false);
        }
        co_return false;
    }

    if (!writer_impl->sse && writer_impl->chunked && !writer_impl->finished) {
        co_await writer.end_chunked();
    }

    if (writer_impl->sse) {
        co_await writer_impl->sse->wait_closed();
        end_sse();
        co_return false;
    }
    if (!writer_impl->sent) {
        co_await send_error(500, std::string{kProtocolErrorBody}, false);
        co_return false;
    }
    co_return keep_alive && writer_impl->keep_alive && !server_->stopping && !shutting_down_;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
boost::asio::awaitable<void> Session::send_error(std::uint16_t status, std::string body, bool keep_alive,
                                                 const Headers& headers) {
    Response response = Response::json(std::move(body), status);
    for (const auto& [name, value] : headers.items()) {
        response.headers.add(name, value);
    }
    co_await send_response(std::move(response), keep_alive);
}

boost::asio::awaitable<void> Session::send_response(Response response, bool keep_alive) {
    const auto head = build_head(response.status, response.headers, false, keep_alive, response.body.size(), true);
    co_await write_raw(head);
    if (!response.body.empty()) {
        co_await write_raw(response.body);
    }
}

boost::asio::awaitable<void> Session::send_head(std::uint16_t status, const Headers& headers, bool chunked,
                                                bool keep_alive, std::size_t content_length,
                                                bool include_content_length) {
    co_await write_raw(build_head(status, headers, chunked, keep_alive, content_length, include_content_length));
}

boost::asio::awaitable<void> Session::write_chunk(std::string_view data) { co_await write_raw(chunk_frame(data)); }

boost::asio::awaitable<void> Session::write_raw(std::string_view data) {
    stream_.expires_after(server_->config.write_timeout);
    boost::system::error_code ec;
    co_await asio::async_write(stream_, asio::buffer(data), asio::redirect_error(asio::use_awaitable, ec));
    if (ec) {
        throw std::system_error(from_boost(ec), "http write");
    }
    server_->stats.bytes_written += data.size();
}

void Session::begin_shutdown() {
    shutting_down_ = true;
    if (active_sse_) {
        asio::co_spawn(
            server_->io, [stream = active_sse_]() -> asio::awaitable<void> { co_await stream->close(); },
            asio::detached);
    } else if (!in_request_) {
        force_close();
    }
}

void Session::force_close() {
    if (active_sse_) {
        active_sse_->abort();
    }
    end_sse();
    boost::system::error_code ec;
    stream_.socket().shutdown(tcp::socket::shutdown_both, ec);
    stream_.socket().close(ec);
}

bool Session::begin_sse() {
    if (sse_slot_ || server_->stats.active_streams >= server_->config.max_event_streams) {
        return false;
    }
    ++server_->stats.active_streams;
    sse_slot_ = true;
    return true;
}

void Session::end_sse() {
    if (!sse_slot_) {
        return;
    }
    sse_slot_ = false;
    active_sse_.reset();
    if (server_->stats.active_streams > 0) {
        --server_->stats.active_streams;
    }
}

void Session::set_active_sse(std::shared_ptr<SseStream> stream) { active_sse_ = std::move(stream); }

void Session::start_sse_watcher(const std::shared_ptr<SseStream>& stream) {
    asio::co_spawn(
        server_->io,
        [weak = weak_from_this(), stream]() -> asio::awaitable<void> {
            auto self = weak.lock();
            if (!self) {
                co_return;
            }
            std::array<char, 1024> buffer{};
            boost::system::error_code ec;
            co_await self->stream_.socket().async_read_some(asio::buffer(buffer),
                                                            asio::redirect_error(asio::use_awaitable, ec));
            if (!stream->closed()) {
                stream->notify_disconnect();
            }
        },
        asio::detached);
}

}  // namespace swarm::net
