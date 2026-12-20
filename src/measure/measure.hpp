#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <vector>

#include "process/cgroup.hpp"
#include "types/types.hpp"

namespace swarm::measure {

struct HostMemory {
    swarm::types::Bytes ram_bytes;
    swarm::types::Bytes mem_available_bytes;
};

struct MemoryMeasurement {
    HostMemory host;
    swarm::process::CgroupMetrics cgroup;

    [[nodiscard]] swarm::types::Bytes available_bytes() const;
};

/** @brief Показатели общей cgroup узла и память компьютера. Ограничения не изменяет. */
class MemoryMeasure {
   public:
    explicit MemoryMeasure(swarm::process::Cgroup group = swarm::process::Cgroup::current());
    [[nodiscard]] MemoryMeasurement read() const;
    [[nodiscard]] static HostMemory host_memory();
    /** @brief Возвращает оценку буферов; при несогласованных данных — nullopt. */
    [[nodiscard]] static std::optional<swarm::types::Bytes> buffers(swarm::types::Bytes used,
                                                                    swarm::types::Bytes weights, swarm::types::Bytes kv,
                                                                    swarm::types::Bytes base);
    /** @brief Рост памяти после базового замера относительно ожидаемого объёма весов, 0…100 %. */
    [[nodiscard]] static std::optional<double> loading_progress(swarm::types::Bytes current, swarm::types::Bytes base,
                                                                swarm::types::Bytes expected_weights);

   private:
    swarm::process::Cgroup group_;
};

struct CpuInfo {
    std::uint32_t logical_cpus;
    std::optional<std::uint32_t> physical_cores;
    std::vector<std::string> flags;  ///< Флаги, общие для всех доступных CPU, включая SIMD.
};

struct CpuMeasureOptions {
    /** @brief Общий объём трёх массивов; должен превышать LLC и помещаться в бюджет узла. */
    std::size_t working_set_bytes = 0;
    /** @brief Одинаковая эталонная полоса для всех узлов, байт/с. */
    swarm::types::BandwidthBps reference_bandwidth_Bps = 0;
    std::uint32_t threads = 0;
    std::chrono::milliseconds duration_per_run{250};
};

inline constexpr CpuMeasureOptions kNodeCpuOptions{.working_set_bytes = 128U << 20U,
                                                   .reference_bandwidth_Bps = 10'000'000'000ULL};

struct CpuMeasurement {
    CpuInfo cpu;
    std::uint32_t threads;
    std::size_t working_set_bytes;
    swarm::types::BandwidthBps single_thread_Bps;
    swarm::types::BandwidthBps mem_bw_Bps;
    swarm::types::CpuScore cpu_score;
};

class CpuMeasure {
   public:
    [[nodiscard]] static CpuInfo info();
    /**
     * @brief Два стриминг-замера: один поток и заданное число потоков.
     * @note Замер CPU нужно запускать в отдельном рабочем потоке, чтобы не задерживать сетевые запросы и таймеры.
     * Отмена возвращает nullopt.
     */
    [[nodiscard]] static std::optional<CpuMeasurement> run(const CpuMeasureOptions& options,
                                                           const std::stop_token& stop = {});

   private:
    struct Impl;
};

using MeasureClock = std::chrono::steady_clock;

/** @brief RTT по времени отправки и получения на одном узле,  удалённые часы не используются. */
[[nodiscard]] swarm::types::RttUs measure_rtt(MeasureClock::time_point sent, MeasureClock::time_point received);

/** @brief Средняя полоса за loading_weights по реально переданным байтам. Один объект на загрузку узла. */
class TransferMeasure {
   public:
    explicit TransferMeasure(swarm::types::Bytes initial_bytes = 0,
                             MeasureClock::time_point started = MeasureClock::now());
    /** @brief Счётчик байтов того же соединения, при нулевом интервале nullopt. */
    [[nodiscard]] std::optional<swarm::types::BandwidthBps> sample(
        swarm::types::Bytes total_bytes, MeasureClock::time_point now = MeasureClock::now()) const;

   private:
    swarm::types::Bytes initial_bytes_;
    MeasureClock::time_point started_;
};

/** @brief Доли времени узлов по таймингам RPC; при нулевой сумме nullopt. Порядок узлов сохраняется. */
[[nodiscard]] std::optional<std::vector<double>> measured_work_share(std::span<const std::chrono::nanoseconds> times);

}  // namespace swarm::measure
