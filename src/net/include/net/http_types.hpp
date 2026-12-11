#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "net/endpoint.hpp"
#include "types/types.hpp"

namespace swarm::net {

using types::Bytes;

enum class HttpMethod : std::uint8_t { Get, Post, Other };

[[nodiscard]] constexpr std::string_view to_string(HttpMethod method) {
    switch (method) {
        case HttpMethod::Get:
            return "GET";
        case HttpMethod::Post:
            return "POST";
        case HttpMethod::Other:
            return "OTHER";
    }
    return "OTHER";
}

[[nodiscard]] constexpr std::optional<HttpMethod> parse_http_method(std::string_view name) {
    if (name == "GET") {
        return HttpMethod::Get;
    }
    if (name == "POST") {
        return HttpMethod::Post;
    }
    return std::nullopt;
}

// Case-insensitive, order-preserving header storage. Methods validate names
// and values and throw std::invalid_argument on CR/LF/NUL injection attempts.
class Headers {
   public:
    void set(std::string_view name, std::string_view value);
    void add(std::string_view name, std::string_view value);
    [[nodiscard]] std::optional<std::string_view> get(std::string_view name) const;
    [[nodiscard]] bool contains(std::string_view name) const;
    void erase(std::string_view name);

    [[nodiscard]] std::size_t count() const { return items_.size(); }
    [[nodiscard]] bool empty() const { return items_.empty(); }
    [[nodiscard]] const std::vector<std::pair<std::string, std::string>>& items() const { return items_; }

   private:
    std::vector<std::pair<std::string, std::string>> items_;
};

struct Request {
    HttpMethod method = HttpMethod::Other;
    std::string target;  // original request-target
    std::string path;    // percent-decoded path, no query
    std::string query;   // raw text after '?', not decoded
    Headers headers;
    std::string body;
    Endpoint remote;
    std::unordered_map<std::string, std::string> params;

    [[nodiscard]] std::string_view header(std::string_view name) const {
        const auto value = headers.get(name);
        return value.value_or(std::string_view{});
    }
};

struct Response {
    std::uint16_t status = 200;
    Headers headers;
    std::string body;

    [[nodiscard]] static Response json(std::string body, std::uint16_t status = 200);
    [[nodiscard]] static Response text(std::string_view body, std::uint16_t status = 200);
    [[nodiscard]] static Response empty(std::uint16_t status);
};

}  // namespace swarm::net
