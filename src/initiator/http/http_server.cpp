#include "http_server.hpp"

#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <iostream>
#include <string_view>
#include <vector>

#include "registry/rpc_state.hpp"

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wall"
#pragma GCC diagnostic ignored "-Wextra"
#pragma GCC diagnostic ignored "-Wpedantic"

#include <boost/asio/strand.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#pragma GCC diagnostic pop

namespace beast = boost::beast;
namespace http = beast::http;
namespace net = boost::asio;
using tcp = boost::asio::ip::tcp;

namespace swarm::initiator {
namespace {

bool is_virtual_interface(std::string_view name) {
    static constexpr std::string_view kPrefixes[] = {"docker", "br-", "veth", "virbr",
                                                     "tun",    "tap", "amn",  "tailscale"};
    return std::ranges::any_of(kPrefixes, [name](std::string_view p) { return name.starts_with(p); });
}

std::string detect_lan_ip() {
    ifaddrs* list = nullptr;
    if (::getifaddrs(&list) != 0) {
        return "127.0.0.1";
    }
    std::string result;
    for (const ifaddrs* it = list; it != nullptr; it = it->ifa_next) {
        if (it->ifa_addr == nullptr || it->ifa_addr->sa_family != AF_INET) {
            continue;
        }
        if ((it->ifa_flags & IFF_LOOPBACK) != 0 || (it->ifa_flags & IFF_UP) == 0) {
            continue;
        }
        if ((it->ifa_flags & IFF_POINTOPOINT) != 0) {
            continue;
        }
        if (is_virtual_interface(it->ifa_name != nullptr ? it->ifa_name : "")) {
            continue;
        }

        std::array<char, INET_ADDRSTRLEN> buf{};
        sockaddr_in sin{};
        std::memcpy(&sin, it->ifa_addr, sizeof(sin));
        if (::inet_ntop(AF_INET, &sin.sin_addr, buf.data(), static_cast<socklen_t>(buf.size())) != nullptr) {
            result = buf.data();
            break;
        }
    }
    ::freeifaddrs(list);
    return result.empty() ? "127.0.0.1" : result;
}

}  // namespace

class HttpServer::Session : public std::enable_shared_from_this<HttpServer::Session> {
   public:
    Session(tcp::socket socket, EventLoop& loop) : socket_(std::move(socket)), loop_(loop) {}

    void run() { do_read(); }

   private:
    void do_read() {
        auto self = shared_from_this();
        http::async_read(socket_, buffer_, request_, [self](beast::error_code ec, std::size_t /*n*/) {
            if (ec == http::error::end_of_stream || ec) {
                self->do_close();
                return;
            }
            self->handle_request();
        });
    }

    void handle_request() {
        const auto target = std::string_view{request_.target().data(), request_.target().size()};
        if (request_.method() == http::verb::post && target == "/agent/v1/join") {
            dispatch_to_loop<HttpJoinRequest>();
        } else if (request_.method() == http::verb::post && target == "/agent/v1/heartbeat") {
            dispatch_to_loop<HttpHeartbeatRequest>();
        } else {
            send_response(HttpResponse{404, "application/json", R"({"error":{"code":"not_found"}})"});
        }
    }

    template <typename Request>
    void dispatch_to_loop() {
        auto self = shared_from_this();
        Request req;
        req.body = std::string{request_.body()};
        req.reply = [self](HttpResponse resp) { self->send_response(std::move(resp)); };
        loop_.post(std::move(req));
    }

    void send_response(HttpResponse resp) {
        auto res = std::make_shared<http::response<http::string_body>>(static_cast<http::status>(resp.status),
                                                                       request_.version());
        res->set(http::field::content_type, resp.content_type);
        res->body() = std::move(resp.body);
        res->prepare_payload();

        auto self = shared_from_this();
        http::async_write(socket_, *res, [self, res](beast::error_code ec, std::size_t /*n*/) {
            if (ec) {
                return;
            }
            self->do_close();
        });
    }

    void do_close() {
        beast::error_code ec;
        socket_.shutdown(tcp::socket::shutdown_send, ec);
        socket_.close(ec);
    }

    tcp::socket socket_;
    EventLoop& loop_;
    beast::flat_buffer buffer_{8192};
    http::request<http::string_body> request_;
};

HttpServer::HttpServer(EventLoop& loop, NodeRegistry& registry, int port)
    : loop_(loop), registry_(registry), acceptor_(net::make_strand(loop.ioc())), requested_port_(port) {}

bool HttpServer::bind() {
    beast::error_code ec;

    const tcp::endpoint endpoint{net::ip::make_address("0.0.0.0", ec), static_cast<uint16_t>(requested_port_)};
    if (ec) {
        return false;
    }

    acceptor_.open(endpoint.protocol(), ec);
    if (ec) {
        return false;
    }

    // SO_REUSEADDR only — no SO_REUSEPORT, so a second bind on an active
    // LISTEN fails with EADDRINUSE (ФТ-1 п.5.3).
    acceptor_.set_option(net::socket_base::reuse_address(true), ec);
    if (ec) {
        return false;
    }

    acceptor_.bind(endpoint, ec);
    if (ec) {
        return false;
    }

    acceptor_.listen(net::socket_base::max_listen_connections, ec);
    if (ec) {
        return false;
    }

    bound_port_ = acceptor_.local_endpoint(ec).port();
    if (ec) {
        return false;
    }

    address_ = detect_lan_ip() + ":" + std::to_string(bound_port_);
    do_accept();
    return true;
}

void HttpServer::do_accept() {
    acceptor_.async_accept(net::make_strand(loop_.ioc()), [this](beast::error_code ec, tcp::socket socket) {
        if (!ec) {
            std::make_shared<Session>(std::move(socket), loop_)->run();
        }
        do_accept();
    });
}

}  // namespace swarm::initiator