#include "console/console.hpp"

#include <optional>
#include <ostream>

#include "autopilot/autopilot.hpp"
#include "console/messages.hpp"
#include "http/backend.hpp"

namespace swarm::initiator::console {
namespace {

std::string_view model_name(std::string_view state) {
    if (state == "not_started") return "не запущена";
    if (state == "placing") return "размещается";
    if (state == "ready") return "готова";
    if (state == "answering") return "отвечает";
    if (state == "rebuild_pending") return "ждёт перестройки";
    return state;
}

std::string_view node_state(std::string_view state) {
    if (state == "joining" || state == "measuring" || state == "idle") return "Подключен";
    if (state == "assigned") return "В составе";
    if (state == "leaving" || state == "left") return "Выход";
    if (state == "lost" || state == "rejected") return "Недоступен";
    return state;
}

void print_value(std::ostream& out, std::optional<double> value) {
    if (value) {
        out << *value;
    } else {
        out << "—";
    }
}

}  // namespace

void print_nodes(std::ostream& out, const http::StateSnapshot& status) {
    out << "Имя | Роль | Память (ГБ) | Слои | RTT (мс) | Доля (%) | Состояние\n";
    for (const auto& node : status.nodes) {
        const bool local = node.role == "initiator";
        out << node.name << " | " << (local ? "Инициатор" : "Сосед") << " | " << node.memory_gb << " | ";
        if (status.model_state == "not_started" || node.layers.empty()) {
            out << "—";
        } else {
            out << node.layers.front();
            if (node.layers.size() > 1) {
                out << "–" << node.layers.back();
            }
        }
        out << " | ";
        print_value(out, local ? std::nullopt : node.rtt_ms);
        out << " | ";
        print_value(out, node.work_share_pct);
        out << " | " << node_state(node.state) << '\n';
    }
    out.flush();
}

namespace {

void print_speed(std::ostream& out, std::string_view label, std::optional<double> speed) {
    out << label << ": ";
    print_value(out, speed);
    out << " т/с\n";
}

void print_status(std::ostream& out, const http::StateSnapshot& status, types::DeploymentId deployment_id) {
    out << "Рой: " << status.state << ". Адрес: " << status.address << '\n'
        << "Модель: " << model_name(status.model_state) << ". Развёртывание: " << deployment_id << '\n';
    if (status.deploy_phase) {
        out << "Фаза: " << *status.deploy_phase << '\n';
    }
    for (const auto& entry : status.progress) {
        out << "  " << entry.name << ": " << entry.progress_pct << "%\n";
    }
    if (status.eta_ms) {
        out << "Осталось: " << *status.eta_ms << " мс\n";
    }
    print_nodes(out, status);
    const auto& speeds = status.speeds;
    if (speeds.s1_single_pc) {
        out << messages::baseline_result(*speeds.s1_single_pc) << '\n';
    }
    if (speeds.baseline_mode == "ram_and_ssd") {
        out << messages::kMmap << '\n';
    }
    print_speed(out, "Прогноз", speeds.predicted_tok_s > 0 ? std::optional{speeds.predicted_tok_s} : std::nullopt);
    print_speed(out, "Факт", speeds.actual_tok_s > 0 ? std::optional{speeds.actual_tok_s} : std::nullopt);
    print_speed(out, "Последний ответ", speeds.last_answer_tok_s);
    out << "Активных запросов: " << status.queue.active << ". В очереди: " << status.queue.waiting << '\n';
    out.flush();
}

}  // namespace

void write_message(std::ostream& out, std::string_view message) {
    out << message;
    if (!message.ends_with('\n')) {
        out << '\n';
    }
    out.flush();
}

void handle_command(const ConsoleCommand& command, autopilot::Autopilot& pilot, const http::StateProvider& state,
                    std::ostream& out) {
    if (command.line == "/start") {
        pilot.on_start();
    } else if (command.line == "/disband") {
        pilot.on_disband();
    } else if (command.line == "/status") {
        print_status(out, state.snapshot(), pilot.deployment_id());
    } else if (command.line == "/help") {
        write_message(out, messages::kHelp);
    } else {
        write_message(out, "Неизвестная команда: " + command.line);
    }
}

}  // namespace swarm::initiator::console
