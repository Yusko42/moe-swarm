#include "session.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include "types/types.hpp"

namespace swarm::auth {

AuthSessionStore::AuthSessionStore(swarm::types::SwarmId swarm_id) : swarm_id_(swarm_id) {}

std::string AuthSessionStore::generate_token() {
    std::array<char, 32> bytes{};
    std::ifstream random("/dev/urandom", std::ios::binary);
    if (!random.read(bytes.data(), static_cast<std::streamsize>(bytes.size()))) {
        throw std::runtime_error("Не удалось получить случайные байты для токена сессии");
    }

    constexpr std::string_view digits = "0123456789abcdef";
    std::string token;
    token.reserve(bytes.size() * 2);
    for (const char value : bytes) {
        const auto byte = static_cast<unsigned char>(value);
        token.push_back(digits[byte >> 4U]);
        token.push_back(digits[byte & 0x0FU]);
    }
    return token;
}

bool AuthSessionStore::equal_tokens(std::string_view left, std::string_view right) {
    if (left.size() != right.size()) {
        return false;
    }
    unsigned int difference = 0;
    for (std::size_t index = 0; index < left.size(); ++index) {
        difference |= static_cast<unsigned int>(static_cast<unsigned char>(left[index])) ^
                      static_cast<unsigned int>(static_cast<unsigned char>(right[index]));
    }
    return difference == 0;
}

AuthCredentials AuthSessionStore::issue(const swarm::types::NodeId& node_id) {
    if (generation_ == std::numeric_limits<std::uint64_t>::max()) {
        throw std::overflow_error("Исчерпаны поколения сессий роя");
    }
    AuthCredentials credentials{.session = {.swarm_id = swarm_id_, .node_id = node_id, .generation = generation_ + 1},
                                .token = generate_token()};
    Entry entry{.session = credentials.session, .token = credentials.token};
    sessions_.insert_or_assign(node_id, std::move(entry));
    ++generation_;
    return credentials;
}

std::optional<AuthSession> AuthSessionStore::bind(const swarm::types::NodeId& node_id, std::string_view token) const {
    const auto found = sessions_.find(node_id);
    if (found == sessions_.end() || !equal_tokens(found->second.token, token)) {
        return std::nullopt;
    }
    return found->second.session;
}

bool AuthSessionStore::validate(const AuthSession& session, std::string_view token) const {
    const auto found = sessions_.find(session.node_id);
    return found != sessions_.end() && found->second.session == session && equal_tokens(found->second.token, token);
}

bool AuthSessionStore::revoke(const swarm::types::NodeId& node_id) { return sessions_.erase(node_id) != 0; }

void AuthSessionStore::clear() { sessions_.clear(); }

}  // namespace swarm::auth
