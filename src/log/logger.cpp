#include "logger.hpp"

#include <spdlog/common.h>
#include <spdlog/fmt/fmt.h>
#include <spdlog/logger.h>
#include <spdlog/sinks/rotating_file_sink.h>

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <filesystem>
#include <memory>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include "types/types.hpp"

struct SwarmLogger::Impl {
    static constexpr std::size_t kMaxRecordBytes = 4096;
    static constexpr std::size_t kFileBytes = std::size_t{10} * 1024 * 1024;
    static constexpr std::uint64_t kMaxJsonInteger = (std::uint64_t{1} << 53U) - 1U;

    explicit Impl(const std::filesystem::path& path, const LogContext& context)
        : swarm_id(uuid_text(context.swarm_id)),
          node_id(uuid_text(context.node_id)),
          // Четыре архива и текущий файл: всего пять файлов.
          logger("swarm", std::make_shared<spdlog::sinks::rotating_file_sink_mt>(path.string(), kFileBytes, 4)) {
        logger.set_pattern("%v");
        logger.set_error_handler([](const std::string& message) { throw std::runtime_error(message); });
        logger.flush_on(spdlog::level::info);
    }

    static std::string uuid_text(const swarm::types::Uuid& id) {
        if ((id[6] & 0xF0U) != 0x40U || (id[8] & 0xC0U) != 0x80U) {
            throw std::invalid_argument("Идентификатор журнала должен быть UUIDv4");
        }
        constexpr std::string_view digits = "0123456789abcdef";
        std::string text;
        text.reserve(36);
        for (std::size_t index = 0; index < id.size(); ++index) {
            if (index == 4 || index == 6 || index == 8 || index == 10) {
                text.push_back('-');
            }
            text.push_back(digits[id[index] >> 4U]);
            text.push_back(digits[id[index] & 0x0FU]);
        }
        return text;
    }

    static bool valid_event(std::string_view name) {
        const auto lower = [](char value) { return value >= 'a' && value <= 'z'; };
        if (name.empty() || !lower(name.front()) || name.back() == '_') {
            return false;
        }
        bool underscore = false;
        for (const char value : name) {
            if (value == '_') {
                if (underscore) {
                    return false;
                }
                underscore = true;
            } else {
                if (!lower(value) && (value < '0' || value > '9')) {
                    return false;
                }
                underscore = false;
            }
        }
        return true;
    }

    static std::string timestamp() {
        const auto now = std::chrono::floor<std::chrono::milliseconds>(std::chrono::system_clock::now());
        const auto seconds = std::chrono::floor<std::chrono::seconds>(now);
        const auto fraction = std::chrono::duration_cast<std::chrono::milliseconds>(now - seconds).count();
        const auto time = std::chrono::system_clock::to_time_t(seconds);
        std::tm utc{};
        std::array<char, 32> date{};
        if (::gmtime_r(&time, &utc) == nullptr ||
            std::strftime(date.data(), date.size(), "%Y-%m-%dT%H:%M:%S", &utc) == 0) {
            throw std::runtime_error("Не удалось получить время записи журнала");
        }
        return spdlog::fmt_lib::format("{}.{:03}Z", date.data(), fraction);
    }

    static nlohmann::json counter(std::uint64_t value) {
        if (value > kMaxJsonInteger) {
            return std::to_string(value);
        }
        return value;
    }

    static void add_fields(nlohmann::json& record, const LogEvent& event) {
        if (event.operation_id) {
            record["operation_id"] = uuid_text(*event.operation_id);
        }
        if (event.deployment_id) {
            if (*event.deployment_id > swarm::types::kMaxDeploymentId) {
                throw std::invalid_argument("deployment_id вне допустимого диапазона");
            }
            record["deployment_id"] = *event.deployment_id;
        }
        if (event.request_id) {
            record["request_id"] = uuid_text(*event.request_id);
        }
        if (event.attempt) {
            if (*event.attempt < swarm::types::kMinAttempt || *event.attempt > swarm::types::kMaxAttempt) {
                throw std::invalid_argument("attempt должен быть равен 1 или 2");
            }
            record["attempt"] = *event.attempt;
        }
        if (event.phase) {
            const auto phase = swarm::types::to_string(*event.phase);
            if (phase.empty()) {
                throw std::invalid_argument("Неизвестная фаза развёртывания");
            }
            record["phase"] = phase;
        }
        if (event.code) {
            const auto code = swarm::types::to_string(*event.code);
            if (code.empty()) {
                throw std::invalid_argument("Неизвестный код ошибки");
            }
            record["code"] = code;
        }
        if (event.bytes) {
            record["bytes"] = counter(*event.bytes);
        }
        if (event.peak_bytes) {
            record["peak_bytes"] = counter(*event.peak_bytes);
        }
        if (event.rtt_us) {
            record["rtt_us"] = *event.rtt_us;
        }
        if (event.bandwidth_Bps) {
            record["bandwidth_Bps"] = counter(*event.bandwidth_Bps);
        }
        if (event.layers) {
            record["layers"] = *event.layers;
        }
        if (event.tokens) {
            record["tokens"] = counter(*event.tokens);
        }
    }

    std::string serialize(const LogEvent& event) const {
        if (!valid_event(event.event)) {
            throw std::invalid_argument("Имя события должно быть в snake_case");
        }
        const auto mono =
            std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
                .count();
        nlohmann::json record{{"timestamp", timestamp()},
                              {"ts_mono_ns", static_cast<std::int64_t>(mono)},
                              {"event", event.event.substr(0, kMaxRecordBytes)},
                              {"swarm_id", swarm_id},
                              {"node_id", node_id}};
        add_fields(record, event);
        auto line = record.dump();
        if (line.size() + 1 > kMaxRecordBytes) {
            // Сокращаем поля, а не готовый JSON; один байт оставляем для перевода строки.
            record.erase("layers");
            record["event"] = "x";
            const auto fixed_size = record.dump().size() - 1;
            auto name = event.event.substr(0, kMaxRecordBytes - 1 - fixed_size);
            while (!name.empty() && name.back() == '_') {
                name.pop_back();
            }
            record["event"] = std::move(name);
            line = record.dump();
        }
        return line;
    }

    std::string swarm_id;
    std::string node_id;
    spdlog::logger logger;
};

SwarmLogger::SwarmLogger(const std::filesystem::path& path, const LogContext& context)
    : impl_(std::make_unique<Impl>(path, context)) {}

SwarmLogger::~SwarmLogger() = default;

void SwarmLogger::write(const LogEvent& event) { impl_->logger.info("{}", impl_->serialize(event)); }

void SwarmLogger::flush() { impl_->logger.flush(); }
