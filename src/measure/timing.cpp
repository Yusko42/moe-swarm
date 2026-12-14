#include <chrono>
#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <vector>

#include "measure.hpp"

namespace swarm::measure {

swarm::types::RttUs measure_rtt(MeasureClock::time_point sent, MeasureClock::time_point received) {
    if (received < sent) {
        throw std::invalid_argument("Время ответа предшествует отправке");
    }
    const auto us = std::chrono::duration<long double, std::micro>(received - sent).count();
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
    const auto seconds = std::chrono::duration<long double>(now - started_).count();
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
