#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <span>
#include <string>

namespace swarm::auth {

using Sha256Digest = std::array<std::uint8_t, 32>;

/** @brief Вычисляет SHA-256 последовательности байт. */
[[nodiscard]] Sha256Digest sha256(std::span<const std::uint8_t> bytes);

/** @brief Читает файл блоками и вычисляет SHA-256; ошибки чтения сообщаются исключением. */
[[nodiscard]] Sha256Digest sha256_file(const std::filesystem::path& path);

/** @brief Представляет хэш в виде 64 шестнадцатеричных символов нижнего регистра. */
[[nodiscard]] std::string sha256_hex(const Sha256Digest& digest);

}  // namespace swarm::auth
