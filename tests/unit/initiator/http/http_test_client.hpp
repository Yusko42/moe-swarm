#pragma once

#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <cctype>
#include <cstdint>
#include <map>
#include <string>
#include <string_view>

namespace swarm::initiator::http::test {

namespace asio = boost::asio;
namespace beast = boost::beast;
namespace beast_http = beast::http;
using tcp = asio::ip::tcp;

struct Received {
    std::uint16_t status = 0;
    std::map<std::string, std::string> headers;
    std::string body;

    [[nodiscard]] std::string header(std::string_view name) const {
        std::string key;
        key.reserve(name.size());
        for (const char ch : name) {
            key.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
        }
        const auto it = headers.find(key);
        return it == headers.end() ? std::string{} : it->second;
    }

    [[nodiscard]] std::string content_type() const { return header("content-type"); }
};

inline std::string lower_ascii(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (const char ch : text) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
    }
    return out;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
inline Received send_request(std::uint16_t port, beast_http::verb method, const std::string& target,
                             const std::string& body = {},
                             const std::map<std::string, std::string>& extra_headers = {}) {
    asio::io_context io;
    tcp::socket socket{io};
    socket.connect({asio::ip::make_address("127.0.0.1"), port});

    beast_http::request<beast_http::string_body> request;
    request.method(method);
    request.target(target);
    request.version(11);
    request.set(beast_http::field::host, "127.0.0.1");
    for (const auto& [name, value] : extra_headers) {
        request.set(name, value);
    }
    if (!body.empty()) {
        request.body() = body;
    }
    request.prepare_payload();
    beast_http::write(socket, request);

    beast::flat_buffer buffer;
    beast_http::response<beast_http::string_body> response;
    beast_http::read(socket, buffer, response);

    Received result;
    result.status = static_cast<std::uint16_t>(response.result_int());
    for (const auto& field : response) {
        result.headers.emplace(lower_ascii(field.name_string()), std::string{field.value()});
    }
    result.body = response.body();
    socket.close();
    return result;
}

}  // namespace swarm::initiator::http::test
