#include <chrono>
#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <type_traits>
#include <vector>

#include "measure.hpp"

namespace swarm::measure {
namespace {

std::chrono::duration<long double, MeasureClock::period> elapsed(MeasureClock::time_point start,
                                                                 MeasureClock::time_point end) {
    using UnsignedTicks = std::make_unsigned_t<MeasureClock::rep>;
    // Порядок меток проверен вызывающим кодом; беззнаковая разность не переполняет знаковый тип.
    const auto ticks = static_cast<UnsignedTicks>(end.time_since_epoch().count()) -
                       static_cast<UnsignedTicks>(start.time_since_epoch().count());
    return std::chrono::duration<long double, MeasureClock::period>{static_cast<long double>(ticks)};
}

}  // namespace

swarm::types::RttUs measure_rtt(MeasureClock::time_point sent, MeasureClock::time_point received) {
    if (received < sent) {
        throw std::invalid_argument("Время ответа предшествует отправке");
    }
    const auto us = std::chrono::duration<long double, std::micro>(elapsed(sent, received)).count();
    if (us > std::numeric_limits<swarm::types::RttUs>::max()) {
        throw std::overflow_error("RTT не помещается в RttUs");
    }
    return static_cast<swarm::types::RttUs>(us);
}

TransferMeasure::TransferMeasure(swarm::types::Bytes initial_bytes, MeasureClock::time_point started)
    : initial_bytes_(initial_bytes), started_(started) {}

std::optional<swarm::types::BandwidthBps> TransferMeasure::sample(swarm::types::Bytes total_bytes,
                                                                  MeasureClock::time_point now) const {
    if (total_bytes < initial_bytes_ || now < started_) {
        throw std::invalid_argument("Счётчик передачи или время уменьшились");
    }
    if (now == started_) {
        return std::nullopt;
    }
    const auto seconds = std::chrono::duration<long double>(elapsed(started_, now)).count();
    const auto rate = static_cast<long double>(total_bytes - initial_bytes_) / seconds;
    if (!std::isfinite(rate) || rate >= std::ldexp(1.0L, 64)) {
        throw std::overflow_error("Измеренная полоса не помещается в BandwidthBps");
    }
    return static_cast<swarm::types::BandwidthBps>(rate);
}

std::optional<std::vector<double>> measured_work_share(std::span<const std::chrono::nanoseconds> times) {
    long double sum = 0;
    for (const auto time : times) {
        if (time.count() < 0) {
            throw std::invalid_argument("Время вычисления узла не может быть отрицательным");
        }
        sum += time.count();
    }
    if (sum == 0) {
        return std::nullopt;
    }
    std::vector<double> shares;
    shares.reserve(times.size());
    for (const auto time : times) {
        shares.push_back(static_cast<double>(time.count() / sum));
    }
    return shares;
}

}  // namespace swarm::measure
