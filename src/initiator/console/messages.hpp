#pragma once

#include <cstdint>
#include <sstream>
#include <string>
#include <string_view>

// Producers pass the formatted text to on_console_message.
namespace swarm::initiator::console::messages {

inline constexpr std::string_view kBaseline = "Замер скорости одного ПК";
inline constexpr std::string_view kHelp =
    "Доступные команды:\n"
    "/start — запустить модель\n"
    "/status — показать состояние роя\n"
    "/disband — расформировать рой\n"
    "/help — показать эту справку";
inline constexpr std::string_view kMmap = "Режим одного ПК: RAM + SSD (mmap)";
inline constexpr std::string_view kAlreadyStarted = "Модель уже запущена";
inline constexpr std::string_view kDisbanded = "Рой расформирован";
inline constexpr std::string_view kCannotPlace = "Недостаточно оперативной памяти для размещения модели";
inline constexpr std::string_view kCannotContinue = "Недостаточно оперативной памяти для продолжения работы модели";

inline std::string joined(std::string_view name, double memory_gb) {
    std::ostringstream text;
    text << "Подключился узел " << name << ": " << memory_gb << " ГБ";
    return text.str();
}

inline std::string left(const std::string& name) { return "Узел " + name + " вышел из роя"; }

inline std::string baseline_result(double speed) {
    std::ostringstream text;
    text << "Один ПК: " << speed << " т/с";
    return text.str();
}

inline std::string ready(double speed, std::string_view host_and_port) {
    std::ostringstream text;
    text << "Модель готова. Скорость генерации " << speed << " т/с. Чат: http://" << host_and_port;
    return text.str();
}

inline std::string restart_placement(const std::string& name) {
    return "Узел " + name + " недоступен. Размещение начато заново";
}

inline std::string probe_timeout(const std::string& name) { return "Модель не отвечает: узел " + name; }

inline std::string insufficient_memory(std::uint64_t required_gb, std::uint64_t provided_gb) {
    return "Недостаточно оперативной памяти роя: требуется " + std::to_string(required_gb) + " ГБ, предоставлено " +
           std::to_string(provided_gb) + " ГБ";
}

inline std::string lost_without_capacity(const std::string& name) {
    return "Узел " + name + " недоступен. " + std::string{kCannotContinue};
}

inline std::string not_notified(const std::string& name) {
    return "Узел " + name + " недоступен, о роспуске не уведомлён";
}

}  // namespace swarm::initiator::console::messages
