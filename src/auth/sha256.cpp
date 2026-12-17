#include "sha256.hpp"

#include <picosha2.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <span>
#include <stdexcept>
#include <string>

namespace swarm::auth {

Sha256Digest sha256(std::span<const std::uint8_t> bytes) {
    picosha2::hash256_one_by_one hasher;
    while (!bytes.empty()) {
        const auto block = bytes.first(std::min(bytes.size(), std::size_t{65536}));
        hasher.process(block.begin(), block.end());
        bytes = bytes.subspan(block.size());
    }
    hasher.finish();
    Sha256Digest digest{};
    hasher.get_hash_bytes(digest.begin(), digest.end());
    return digest;
}

Sha256Digest sha256_file(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    if (!input.is_open()) {
        throw std::runtime_error("Не удалось открыть файл для SHA-256: " + path.string());
    }
    picosha2::hash256_one_by_one hasher;
    std::array<char, 65536> buffer{};
    while (input) {
        input.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        hasher.process(buffer.begin(), std::next(buffer.begin(), input.gcount()));
    }
    if (input.bad() || !input.eof()) {
        throw std::runtime_error("Не удалось прочитать файл для SHA-256: " + path.string());
    }
    hasher.finish();
    Sha256Digest digest{};
    hasher.get_hash_bytes(digest.begin(), digest.end());
    return digest;
}

std::string sha256_hex(const Sha256Digest& digest) {
    return picosha2::bytes_to_hex_string(digest.begin(), digest.end());
}

}  // namespace swarm::auth
