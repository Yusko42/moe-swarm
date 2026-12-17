#include "net/http_types.hpp"

#include <boost/algorithm/cxx11/all_of.hpp>
#include <boost/algorithm/cxx11/any_of.hpp>
#include <boost/algorithm/string/predicate.hpp>
#include <cctype>
#include <stdexcept>

namespace swarm::net {
namespace {

[[nodiscard]] bool is_token_char(char value) {
    const auto byte = static_cast<unsigned char>(value);
    if (std::isalnum(byte) != 0) {
        return true;
    }
    switch (value) {
        case '!':
        case '#':
        case '$':
        case '%':
        case '&':
        case '\'':
        case '*':
        case '+':
        case '-':
        case '.':
        case '^':
        case '_':
        case '`':
        case '|':
        case '~':
            return true;
        default:
            return false;
    }
}

void validate_name(std::string_view name) {
    if (name.empty() || !boost::algorithm::all_of(name, is_token_char)) {
        throw std::invalid_argument("HTTP header name is invalid");
    }
}

void validate_value(std::string_view value) {
    if (boost::algorithm::any_of(value, [](char ch) { return ch == '\r' || ch == '\n' || ch == '\0'; })) {
        throw std::invalid_argument("HTTP header value contains a control character");
    }
}

}  // namespace

// Header names and values are both string views by nature; the call sites name
// them clearly and the parameters are validated independently.
void Headers::set(std::string_view name, std::string_view value) {  // NOLINT(bugprone-easily-swappable-parameters)
    validate_name(name);
    validate_value(value);
    erase(name);
    items_.emplace_back(std::string{name}, std::string{value});
}

void Headers::add(std::string_view name, std::string_view value) {  // NOLINT(bugprone-easily-swappable-parameters)
    validate_name(name);
    validate_value(value);
    items_.emplace_back(std::string{name}, std::string{value});
}

std::optional<std::string_view> Headers::get(std::string_view name) const {
    for (const auto& [candidate, value] : items_) {
        if (boost::algorithm::iequals(candidate, name)) {
            return std::string_view{value};
        }
    }
    return std::nullopt;
}

bool Headers::contains(std::string_view name) const { return get(name).has_value(); }

void Headers::erase(std::string_view name) {
    std::erase_if(items_, [name](const auto& item) { return boost::algorithm::iequals(item.first, name); });
}

Response Response::json(std::string body, std::uint16_t status) {
    Response response;
    response.status = status;
    response.headers.set("Content-Type", "application/json");
    response.body = std::move(body);
    return response;
}

Response Response::text(std::string_view body, std::uint16_t status) {
    Response response;
    response.status = status;
    response.headers.set("Content-Type", "text/plain; charset=utf-8");
    response.body = std::string{body};
    return response;
}

Response Response::empty(std::uint16_t status) {
    Response response;
    response.status = status;
    return response;
}

}  // namespace swarm::net
