#pragma once  // NOLINT(portability-avoid-pragma-once)

#include <boost/asio/io_context.hpp>
#include <cstddef>
#include <cstdint>
#include <iosfwd>
#include <memory>
#include <optional>
#include <string>

#include "types/types.hpp"

namespace swarm::neighbor {

/** @brief Согласованный снимок данных агента для вывода в терминал. */
struct NeighborConsoleStatus {
    std::string swarm_address;
    swarm::types::NodeState state = swarm::types::NodeState::Joining;
    swarm::types::ModelState model_state = swarm::types::ModelState::NotStarted;
    swarm::types::Bytes provided_bytes = 0;
    std::optional<swarm::types::Bytes> used_bytes;
    std::optional<swarm::types::Bytes> weights_bytes;
    std::optional<swarm::types::Bytes> kv_bytes;
    std::optional<swarm::types::Bytes> base_bytes;
    std::size_t active_answers = 0;
};

/** @brief Действия агента; реализация и все вызовы работают в одном цикле событий. */
class NeighborConsoleActions {
   public:
    virtual ~NeighborConsoleActions() = default;

    NeighborConsoleActions(const NeighborConsoleActions&) = delete;
    NeighborConsoleActions& operator=(const NeighborConsoleActions&) = delete;
    NeighborConsoleActions(NeighborConsoleActions&&) = delete;
    NeighborConsoleActions& operator=(NeighborConsoleActions&&) = delete;

    [[nodiscard]] virtual NeighborConsoleStatus status() const = 0;

    /** @brief Запрашивает выход; force означает повторный /leave. */
    virtual void request_leave(bool force) = 0;

   protected:
    NeighborConsoleActions() = default;
};

/** @brief События агента для предусмотренных архитектурой сообщений. */
enum class NeighborConsoleNotice : std::uint8_t {
    Connected,
    ConnectionFailed,
    JoinWaitingForAnswers,
    JoinWaitingForPlacement,
    LeaveWaitingForAnswers,
    LeaveWaitingForPlacement,
    Left,
    Disbanded,
    ConnectionLost,
};

/**
 * @brief Асинхронный ввод /status и /leave и вывод сообщений Соседа.
 * @note Методы и обработчики вызываются в одном потоке io_context.
 * @note Агент (actions) и поток вывода (output) должны оставаться доступными,
 * пока работает console. При уничтожении console ожидание ввода прекращается.
 */
class NeighborConsole {
   public:
    /** @param input_fd Дескриптор терминала или канала 0 соответствует stdin */
    NeighborConsole(boost::asio::io_context& context, NeighborConsoleActions& actions, std::ostream& output,
                    int input_fd = 0);
    ~NeighborConsole();

    NeighborConsole(const NeighborConsole&) = delete;
    NeighborConsole& operator=(const NeighborConsole&) = delete;
    NeighborConsole(NeighborConsole&&) = delete;
    NeighborConsole& operator=(NeighborConsole&&) = delete;

    /** @brief Начинает чтение. Повторный запуск после stop() не поддерживается. */
    void start();

    /** @brief Прекращает чтение, не останавливая чужой io_context. */
    void stop();

    /** @brief Выводит событие агента; терминальные события прекращают чтение. */
    void notify(NeighborConsoleNotice notice);

   private:
    class Session;
    std::shared_ptr<Session> session_;
};

}  // namespace swarm::neighbor
