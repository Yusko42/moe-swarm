#include <sched.h>

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <iterator>
#include <latch>
#include <optional>
#include <set>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "measure.hpp"

namespace swarm::measure {

struct CpuMeasure::Impl {
    static std::string trimmed(const std::string& text) {
        const auto first = text.find_first_not_of(" \t\r");
        if (first == std::string::npos) {
            return {};
        }
        return text.substr(first, text.find_last_not_of(" \t\r") - first + 1);
    }

    static CpuInfo read_info() {
        cpu_set_t allowed;
        CPU_ZERO(&allowed);
        if (::sched_getaffinity(0, sizeof(allowed), &allowed) < 0) {
            throw std::runtime_error("Не удалось определить доступные CPU");
        }
        std::ifstream input("/proc/cpuinfo");
        if (!input) {
            throw std::runtime_error("Не удалось открыть /proc/cpuinfo");
        }
        std::optional<unsigned int> processor;
        std::string socket;
        std::string core;
        std::set<std::string> flags;
        std::set<std::string> common;
        std::set<std::pair<std::string, std::string>> physical;
        std::uint32_t count = 0;
        bool topology = true;
        auto commit = [&] {
            if (processor && *processor < CPU_SETSIZE && CPU_ISSET(*processor, &allowed)) {
                if (count == 0) {
                    common = flags;
                } else {
                    std::set<std::string> intersection;
                    std::ranges::set_intersection(common, flags, std::inserter(intersection, intersection.end()));
                    common = std::move(intersection);
                }
                ++count;
                topology = topology && !socket.empty() && !core.empty();
                physical.emplace(socket, core);
            }
            processor.reset();
            socket.clear();
            core.clear();
            flags.clear();
        };
        std::string line;
        while (std::getline(input, line)) {
            if (line.empty()) {
                commit();
                continue;
            }
            const auto colon = line.find(':');
            if (colon == std::string::npos) {
                continue;
            }
            const auto key = trimmed(line.substr(0, colon));
            const auto value = trimmed(line.substr(colon + 1));
            if (key == "processor") {
                unsigned int id = 0;
                const auto parsed = std::from_chars(value.data(), value.data() + value.size(), id);
                if (parsed.ec != std::errc{} || parsed.ptr != value.data() + value.size()) {
                    throw std::runtime_error("Некорректный номер CPU в /proc/cpuinfo");
                }
                processor = id;
            } else if (key == "physical id") {
                socket = value;
            } else if (key == "core id") {
                core = value;
            } else if (key == "flags") {
                std::istringstream words(value);
                std::string flag;
                while (words >> flag) {
                    flags.insert(flag);
                }
            }
        }
        commit();
        if (input.bad() || count == 0 || count != static_cast<unsigned int>(CPU_COUNT(&allowed))) {
            throw std::runtime_error("Не удалось прочитать все доступные CPU из /proc/cpuinfo");
        }
        CpuInfo result{.logical_cpus = count,
                       .physical_cores = std::nullopt,
                       .flags = std::vector<std::string>(common.begin(), common.end())};
        if (topology) {
            result.physical_cores = static_cast<std::uint32_t>(physical.size());
        }
        return result;
    }

    static void stream(std::span<double> out, std::span<const double> left, std::span<const double> right) {
        for (std::size_t index = 0; index < out.size(); ++index) {
            out[index] = left[index] + 3.0 * right[index];
        }
        // Запрещаем удалять повторные проходы как неиспользуемые записи.
        std::atomic_signal_fence(std::memory_order_seq_cst);
    }

    static swarm::types::BandwidthBps bandwidth(std::vector<double>& out, const std::vector<double>& left,
                                                const std::vector<double>& right, std::uint32_t threads,
                                                std::chrono::milliseconds duration, std::stop_token stop) {
        std::latch ready(threads);
        std::atomic<bool> start{false};
        std::atomic<bool> abort{false};
        std::vector<long double> traffic(threads);
        std::vector<std::jthread> workers;
        workers.reserve(threads);
        MeasureClock::time_point deadline;
        try {
            for (std::uint32_t thread = 0; thread < threads; ++thread) {
                workers.emplace_back([&, thread] {
                    const auto begin = out.size() / threads * thread;
                    const auto end = thread + 1 == threads ? out.size() : out.size() / threads * (thread + 1);
                    ready.count_down();
                    start.wait(false, std::memory_order_acquire);
                    if (abort.load(std::memory_order_relaxed)) {
                        return;
                    }
                    long double bytes = 0;
                    while (MeasureClock::now() < deadline && !stop.stop_requested()) {
                        for (auto offset = begin;
                             offset < end && !stop.stop_requested() && MeasureClock::now() < deadline;) {
                            const auto size = std::min(end - offset, std::size_t{32768});
                            stream(std::span(out).subspan(offset, size), std::span(left).subspan(offset, size),
                                   std::span(right).subspan(offset, size));
                            bytes += static_cast<long double>(size) * sizeof(double) * 3;
                            offset += size;
                        }
                    }
                    traffic[thread] = bytes;
                });
            }
        } catch (...) {
            abort.store(true, std::memory_order_relaxed);
            start.store(true, std::memory_order_release);
            start.notify_all();
            throw;
        }
        ready.wait();
        const auto started = MeasureClock::now();
        deadline = started + duration;
        start.store(true, std::memory_order_release);
        start.notify_all();
        workers.clear();
        const auto seconds = std::chrono::duration<long double>(MeasureClock::now() - started).count();
        long double bytes = 0;
        for (const auto value : traffic) {
            bytes += value;
        }
        if (seconds <= 0 || (bytes == 0 && !stop.stop_requested())) {
            throw std::runtime_error("За время замера CPU не удалось выполнить ни одного прохода");
        }
        const auto rate = bytes / seconds;
        if (!std::isfinite(rate) || rate >= std::ldexp(1.0L, 64)) {
            throw std::overflow_error("Не удалось представить измеренную полосу памяти");
        }
        return static_cast<swarm::types::BandwidthBps>(rate);
    }
};

CpuInfo CpuMeasure::info() { return Impl::read_info(); }

std::optional<CpuMeasurement> CpuMeasure::run(const CpuMeasureOptions& options, const std::stop_token& stop) {
    if (stop.stop_requested()) {
        return std::nullopt;
    }
    if (options.duration_per_run <= std::chrono::milliseconds::zero() || options.duration_per_run.count() > 4000 ||
        options.reference_bandwidth_Bps == 0) {
        throw std::invalid_argument("Нужны положительный эталон полосы и длительность замера от 1 до 4000 мс");
    }
    auto cpu = info();
    const auto threads = options.threads == 0 ? cpu.logical_cpus : options.threads;
    const auto elements = options.working_set_bytes / (sizeof(double) * 3);
    if (threads > cpu.logical_cpus || elements / threads < 4096) {
        throw std::invalid_argument("Недостаточный объём массивов или слишком много потоков для замера CPU");
    }
    std::vector<double> out(elements);
    std::vector<double> left(elements, 1.0);
    std::vector<double> right(elements, 2.0);
    const auto single = Impl::bandwidth(out, left, right, 1, options.duration_per_run, stop);
    if (stop.stop_requested()) {
        return std::nullopt;
    }
    const auto parallel = Impl::bandwidth(out, left, right, threads, options.duration_per_run, stop);
    if (stop.stop_requested()) {
        return std::nullopt;
    }
    return CpuMeasurement{
        .cpu = std::move(cpu),
        .threads = threads,
        .working_set_bytes = elements * sizeof(double) * 3,
        .single_thread_Bps = single,
        .mem_bw_Bps = parallel,
        .cpu_score = static_cast<double>(parallel) / static_cast<double>(options.reference_bandwidth_Bps)};
}

}  // namespace swarm::measure
