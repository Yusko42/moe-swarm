#include "console.hpp"

#include <unistd.h>

#include <array>
#include <boost/asio/buffer.hpp>
#include <boost/asio/error.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/posix/stream_descriptor.hpp>
#include <boost/system/error_code.hpp>  // IWYU pragma: keep
#include <boost/system/system_error.hpp>
#include <cerrno>
#include <cstddef>
#include <exception>
#include <iomanip>
#include <ios>
#include <locale>
#include <memory>
#include <optional>
#include <ostream>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>

#include "types/types.hpp"

namespace swarm::neighbor {

class NeighborConsole::Session final : public std::enable_shared_from_this<Session> {
   public:
    Session(boost::asio::io_context& context, NeighborConsoleActions& actions, std::ostream& output, int input_fd)
        : input_(context), actions_(&actions), output_(&output) {
        const int descriptor = ::dup(input_fd);
        if (descriptor == -1) {
            throw std::system_error(errno, std::generic_category(), "Не удалось открыть консольный ввод");
        }
        // Определение доступно через публичный заголовок Boost.System.
        boost::system::error_code error;  // NOLINT(misc-include-cleaner)
        std::ignore = input_.assign(descriptor, error);
        if (error) {
            ::close(descriptor);
            throw boost::system::system_error(error);
        }
    }

    void start() {
        if (!started_ && !stopped_) {
            started_ = true;
            read();
        }
    }

    void stop() {
        stopped_ = true;
        boost::system::error_code ignored;
        std::ignore = input_.close(ignored);
    }

   private:
    void read() {
        input_.async_read_some(boost::asio::buffer(buffer_),
                               [self = shared_from_this()](boost::system::error_code error, std::size_t size) {
                                   if (self->stopped_) {
                                       return;
                                   }
                                   self->consume(size);
                                   if (self->stopped_) {
                                       return;
                                   }
                                   if (error) {
                                       self->finish_input(error);
                                   } else {
                                       self->read();
                                   }
                               });
    }

    void consume(std::size_t size) {
        for (std::size_t index = 0; index < size && !stopped_; ++index) {
            const char value = buffer_.at(index);
            if (value == '\n') {
                if (!discarding_) {
                    command(line_);
                }
                line_.clear();
                discarding_ = false;
            } else if (!discarding_) {
                if (line_.size() == kMaxLineBytes) {
                    line_.clear();
                    discarding_ = true;
                    message("Команда слишком длинная");
                } else {
                    line_.push_back(value);
                }
            }
        }
    }

    void finish_input(boost::system::error_code error) {
        if (error == boost::asio::error::eof && !discarding_ && !line_.empty()) {
            command(line_);
            line_.clear();
        } else if (error != boost::asio::error::eof) {
            message("Ошибка чтения консоли: " + error.message());
        }
        stop();
        if (!terminal_ && !leave_requested_) {
            try {
                leave(false);
            } catch (const std::exception& failure) {
                message("Не удалось запросить выход: " + std::string(failure.what()));
            }
        }
    }

    void command(std::string_view line) {
        const auto first = line.find_first_not_of(" \t\r");
        if (first == std::string_view::npos) {
            return;
        }
        line = line.substr(first, line.find_last_not_of(" \t\r") - first + 1);
        try {
            if (line == "/status") {
                print_status(actions_->status());
            } else if (line == "/leave") {
                leave(leave_requested_);
            } else {
                message("Неизвестная команда. Доступны /status и /leave");
            }
        } catch (const std::exception& error) {
            message("Не удалось выполнить команду: " + std::string(error.what()));
        }
    }

    void leave(bool force) {
        const bool previous = leave_requested_;
        leave_requested_ = true;
        try {
            actions_->request_leave(force);
        } catch (...) {
            leave_requested_ = previous;
            throw;
        }
    }

    static std::string gib(swarm::types::Bytes bytes) {
        std::ostringstream text;
        text.imbue(std::locale::classic());
        text << std::fixed << std::setprecision(2)
             << static_cast<double>(bytes) / static_cast<double>(swarm::types::kGib);
        return text.str();
    }

    static std::string memory(std::optional<swarm::types::Bytes> bytes) {
        return bytes ? gib(*bytes) + " ГБ" : "нет данных";
    }

    static std::string_view state_name(swarm::types::NodeState state) {
        switch (state) {
            case swarm::types::NodeState::Joining:
                return "Подключение";
            case swarm::types::NodeState::Measuring:
                return "Измерение ресурсов";
            case swarm::types::NodeState::Idle:
                return "Подключен";
            case swarm::types::NodeState::Assigned:
                return "В составе";
            case swarm::types::NodeState::Leaving:
                return "Выход";
            case swarm::types::NodeState::Left:
                return "Вышел";
            case swarm::types::NodeState::Lost:
                return "Недоступен";
            case swarm::types::NodeState::Rejected:
                return "Подключение отклонено";
        }
        return "Неизвестно";
    }

    void print_status(const NeighborConsoleStatus& status) {
        std::optional<swarm::types::Bytes> buffers;
        if (status.used_bytes && status.weights_bytes && status.kv_bytes && status.base_bytes) {
            auto remaining = *status.used_bytes;
            bool consistent = true;
            for (const auto part : {*status.weights_bytes, *status.kv_bytes, *status.base_bytes}) {
                if (part > remaining) {
                    consistent = false;
                    break;
                }
                remaining -= part;
            }
            if (consistent) {
                buffers = remaining;
            }
        }
        std::ostringstream text;
        text << "Адрес роя: " << status.swarm_address << '\n'
             << "Состояние: " << state_name(status.state) << '\n'
             << "Отдано: " << gib(status.provided_bytes) << " ГБ\n"
             << "Занято: " << memory(status.used_bytes) << '\n'
             << "Веса: " << memory(status.weights_bytes) << '\n'
             << "KV: " << memory(status.kv_bytes) << '\n'
             << "Буферы (оценка): " << memory(buffers);
        message(text.str());
    }

   public:
    void notify(NeighborConsoleNotice notice) {
        if (terminal_) {
            return;
        }
        switch (notice) {
            case NeighborConsoleNotice::Connected: {
                const auto status = actions_->status();
                message("Вы в рое " + status.swarm_address + ". Отдано " + gib(status.provided_bytes) + " ГБ, занято " +
                        memory(status.used_bytes));
                if (status.model_state == swarm::types::ModelState::NotStarted) {
                    message("Узел подключён. Ожидание запуска модели");
                }
                break;
            }
            case NeighborConsoleNotice::ConnectionFailed:
                message("Рой по адресу " + actions_->status().swarm_address + " не отвечает. Проверьте адрес и сеть");
                finish();
                break;
            case NeighborConsoleNotice::JoinWaitingForAnswers:
                message("Узел будет включён в работу после текущих ответов");
                break;
            case NeighborConsoleNotice::JoinWaitingForPlacement:
                message("Подключение завершится после размещения модели");
                break;
            case NeighborConsoleNotice::LeaveWaitingForAnswers:
                leave_requested_ = true;
                message("Идут ответы пользователям: " + std::to_string(actions_->status().active_answers) +
                        ". Выход будет выполнен после них. Чтобы выйти сразу, введите /leave ещё раз");
                break;
            case NeighborConsoleNotice::LeaveWaitingForPlacement:
                leave_requested_ = true;
                message("Идёт размещение модели. Выход будет выполнен после него");
                break;
            case NeighborConsoleNotice::Left:
                message("Вы вышли из роя. Память освобождена: " + gib(actions_->status().provided_bytes) + " ГБ");
                finish();
                break;
            case NeighborConsoleNotice::Disbanded:
                message("Рой расформирован Инициатором. Память освобождена");
                finish();
                break;
            case NeighborConsoleNotice::ConnectionLost:
                message("Связь с роем потеряна. Память освобождена");
                finish();
                break;
        }
    }

   private:
    void finish() {
        terminal_ = true;
        stop();
    }

    void message(const std::string& text) { *output_ << text << '\n' << std::flush; }

    static constexpr std::size_t kMaxLineBytes = 4096;
    boost::asio::posix::stream_descriptor input_;
    NeighborConsoleActions* actions_;
    std::ostream* output_;
    std::array<char, 512> buffer_{};
    std::string line_;
    bool started_ = false;
    bool stopped_ = false;
    bool discarding_ = false;
    bool leave_requested_ = false;
    bool terminal_ = false;
};

NeighborConsole::NeighborConsole(boost::asio::io_context& context, NeighborConsoleActions& actions,
                                 std::ostream& output, int input_fd)
    : session_(std::make_shared<Session>(context, actions, output, input_fd)) {}

NeighborConsole::~NeighborConsole() { session_->stop(); }

void NeighborConsole::start() { session_->start(); }

void NeighborConsole::stop() { session_->stop(); }

void NeighborConsole::notify(NeighborConsoleNotice notice) { session_->notify(notice); }

}  // namespace swarm::neighbor
