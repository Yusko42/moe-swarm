#include "dispatcher/uuid.hpp"

#include <array>
#include <cstddef>
#include <cstdint>

namespace swarm::initiator::dispatcher {
namespace {

[[nodiscard]] constexpr std::optional<std::uint8_t> hex_value(char value) {
    if (value >= '0' && value <= '9') {
        return static_cast<std::uint8_t>(value - '0');
    }
    if (value >= 'a' && value <= 'f') {
        return static_cast<std::uint8_t>(value - 'a' + 10);
    }
    if (value >= 'A' && value <= 'F') {
        return static_cast<std::uint8_t>(value - 'A' + 10);
    }
    return std::nullopt;
}

constexpr std::array<std::size_t, 4> kHyphens{8, 13, 18, 23};

[[nodiscard]] constexpr bool is_hyphen_position(std::size_t position) {
    for (const auto hyphen : kHyphens) {
        if (position == hyphen) {
            return true;
        }
    }
    return false;
}

}  // namespace

std::optional<types::Uuid> parse_uuid(std::string_view text) {
    if (text.size() != 36) {
        return std::nullopt;
    }

    types::Uuid id{};
    std::size_t index = 0;
    std::size_t byte = 0;

    while (index < text.size()) {
        if (is_hyphen_position(index)) {
            if (text[index] != '-') {
                return std::nullopt;
            }
            ++index;
            continue;
        }

        if (index + 1 >= text.size()) {
            return std::nullopt;
        }

        const auto high = hex_value(text[index]);
        const auto low = hex_value(text[index + 1]);
        if (!high.has_value() || !low.has_value() || byte >= id.size()) {
            return std::nullopt;
        }

        id[byte] = static_cast<std::uint8_t>((static_cast<unsigned>(*high) << 4U) | static_cast<unsigned>(*low));
        ++byte;
        index += 2;
    }

    if (byte != id.size()) {
        return std::nullopt;
    }

    const auto version = hex_value(text[14]);
    const auto variant = hex_value(text[19]);
    if (!version.has_value() || !variant.has_value() || *version != 4U || (*variant & 0x0CU) != 0x08U) {
        return std::nullopt;
    }
    return id;
}

std::string format_uuid(const types::Uuid& id) {
    static constexpr std::string_view kHex = "0123456789abcdef";

    std::string text;
    text.reserve(36);

    for (std::size_t index = 0; index < id.size(); ++index) {
        if (index == 4 || index == 6 || index == 8 || index == 10) {
            text.push_back('-');
        }
        text.push_back(kHex[id[index] >> 4U]);
        text.push_back(kHex[id[index] & 0x0FU]);
    }
    return text;
}

}  // namespace swarm::initiator::dispatcher
