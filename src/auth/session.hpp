#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>

#include "types/types.hpp"

namespace swarm::auth {

/** @brief Привязка соединения к узлу и конкретной выдаче токена. */
struct AuthSession {
    swarm::types::SwarmId swarm_id;
    swarm::types::NodeId node_id;
    std::uint64_t generation;

    bool operator==(const AuthSession&) const = default;
};

/** @brief Данные для ответа на регистрацию. Токен не записывается в журнал. */
struct AuthCredentials {
    AuthSession session;
    std::string token;
};

/**
 * @brief Сессии одного роя. Используется в потоке владельца состояния.
 * @note Токен постоянен до повторной выдачи, revoke() или clear().
 */
class AuthSessionStore {
   public:
    explicit AuthSessionStore(swarm::types::SwarmId swarm_id);

    AuthSessionStore(const AuthSessionStore&) = delete;
    AuthSessionStore& operator=(const AuthSessionStore&) = delete;
    AuthSessionStore(AuthSessionStore&&) = delete;
    AuthSessionStore& operator=(AuthSessionStore&&) = delete;
    ~AuthSessionStore() = default;

    /** @brief Выдаёт новый токен; предыдущая сессия этого узла становится недействительной. */
    [[nodiscard]] AuthCredentials issue(const swarm::types::NodeId& node_id);

    /** @brief Проверяет токен и возвращает привязку для сохранения в соединении. */
    [[nodiscard]] std::optional<AuthSession> bind(const swarm::types::NodeId& node_id, std::string_view token) const;

    /** @brief Проверяет токен каждого запроса и действительность привязки соединения. */
    [[nodiscard]] bool validate(const AuthSession& session, std::string_view token) const;

    /** @brief Отзывает токен узла; возвращает true, если сессия существовала. */
    bool revoke(const swarm::types::NodeId& node_id);

    /** @brief Отзывает все сессии при роспуске роя. */
    void clear();

   private:
    struct Entry {
        AuthSession session;
        std::string token;
    };

    static std::string generate_token();
    static bool equal_tokens(std::string_view left, std::string_view right);

    swarm::types::SwarmId swarm_id_;
    std::map<swarm::types::NodeId, Entry> sessions_;
    std::uint64_t generation_ = 0;
};

}  // namespace swarm::auth
