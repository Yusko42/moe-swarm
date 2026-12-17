#include "logger.hpp"

#include <spdlog/common.h>
#include <spdlog/fmt/fmt.h>
#include <spdlog/logger.h>
#include <spdlog/sinks/rotating_file_sink.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "types/types.hpp"

namespace swarm::log {

struct SwarmLogger::Impl {
    static constexpr std::size_t kMaxRecordBytes = 4096;
    static constexpr std::size_t kFileBytes = std::size_t{10} * 1024 * 1024;
    static constexpr std::uint64_t kMaxJsonInteger = (std::uint64_t{1} << 53U) - 1U;

    explicit Impl(const std::filesystem::path& path, const LogContext& context)
        : swarm_id(uuid_text(context.swarm_id)),
          node_id(uuid_text(context.node_id)),
          // Четыре архива и текущий файл: всего пять файлов.
          logger("swarm", open_sink(path)) {
        logger.set_pattern("%v");
        logger.set_error_handler([](const std::string& message) { throw std::runtime_error(message); });
        logger.flush_on(spdlog::level::info);
    }

    static void repair_tail(const std::filesystem::path& path) {
        std::error_code error;
        const bool present = std::filesystem::exists(path, error);
        if (error) throw std::filesystem::filesystem_error("Не удалось проверить журнал", path, error);
        if (!present) return;
        if (!std::filesystem::is_regular_file(path)) {
            throw std::runtime_error("Журнал должен быть обычным файлом: " + path.string());
        }
        std::ifstream input(path, std::ios::binary | std::ios::ate);
        if (!input || input.tellg() < 0) {
            throw std::runtime_error("Не удалось прочитать конец журнала: " + path.string());
        }
        const auto size = static_cast<std::streamoff>(input.tellg());
        auto end = size;
        std::array<char, kMaxRecordBytes> buffer{};
        while (end > 0) {
            const auto count = std::min(end, static_cast<std::streamoff>(buffer.size()));
            input.seekg(end - count);
            if (!input.read(buffer.data(), count)) {
                throw std::runtime_error("Ошибка чтения конца журнала: " + path.string());
            }
            for (auto index = count; index > 0; --index) {
                if (buffer[static_cast<std::size_t>(index - 1)] == '\n') {
                    const auto keep = end - count + index;
                    input.close();
                    if (keep != size) std::filesystem::resize_file(path, static_cast<std::uintmax_t>(keep));
                    return;
                }
            }
            end -= count;
        }
        input.close();
        if (size != 0) std::filesystem::resize_file(path, 0);
    }

    static std::shared_ptr<spdlog::sinks::rotating_file_sink_mt> open_sink(const std::filesystem::path& path) {
        repair_tail(path);
        return std::make_shared<spdlog::sinks::rotating_file_sink_mt>(path.string(), kFileBytes, 4);
    }

    void check_healthy() const {
        if (failed) throw std::runtime_error("После ошибки записи журнал нужно открыть повторно");
    }

    void write(std::string_view line) {
        const std::lock_guard lock(mutex);
        check_healthy();
        try {
            logger.info("{}", line);
        } catch (...) {
            failed = true;
            throw;
        }
    }

    void flush() {
        const std::lock_guard lock(mutex);
        check_healthy();
        try {
            logger.flush();
        } catch (...) {
            failed = true;
            throw;
        }
    }

    static nlohmann::json monotonic_integer(std::int64_t value) {
        const auto bound = static_cast<std::int64_t>(kMaxJsonInteger);
        if (value > bound || value < -bound) return std::to_string(value);
        return value;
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
                              {"ts_mono_ns", monotonic_integer(static_cast<std::int64_t>(mono))},
                              {"event", event.event},
                              {"swarm_id", swarm_id},
                              {"node_id", node_id}};
        add_fields(record, event);
        auto line = record.dump();
        if (line.size() + 1 > kMaxRecordBytes) {
            // Имя события сохраняем; сокращается только список слоёв.
            record.erase("layers");
            if (record.dump().size() + 1 > kMaxRecordBytes) {
                throw std::invalid_argument("Имя события не помещается в запись журнала до 4 КиБ");
            }
            if (event.layers) {
                record["layers"] = nlohmann::json::array();
                if (record.dump().size() + 1 > kMaxRecordBytes) {
                    record.erase("layers");
                } else {
                    std::size_t low = 0;
                    auto high = event.layers->size();
                    while (low < high) {
                        const auto mid = low + (high - low + 1) / 2;
                        record["layers"] = std::vector<swarm::types::LayerIndex>(
                            event.layers->begin(), std::next(event.layers->begin(), static_cast<std::ptrdiff_t>(mid)));
                        if (record.dump().size() + 1 <= kMaxRecordBytes)
                            low = mid;
                        else
                            high = mid - 1;
                    }
                    record["layers"] = std::vector<swarm::types::LayerIndex>(
                        event.layers->begin(), std::next(event.layers->begin(), static_cast<std::ptrdiff_t>(low)));
                }
            }
            line = record.dump();
        }
        return line;
    }

    std::string swarm_id;
    std::string node_id;
    spdlog::logger logger;
    std::mutex mutex;
    bool failed = false;
};

SwarmLogger::SwarmLogger(const std::filesystem::path& path, const LogContext& context)
    : impl_(std::make_unique<Impl>(path, context)) {}

SwarmLogger::~SwarmLogger() = default;

void SwarmLogger::write(const LogEvent& event) { impl_->write(impl_->serialize(event)); }

void SwarmLogger::flush() { impl_->flush(); }

}  // namespace swarm::log
