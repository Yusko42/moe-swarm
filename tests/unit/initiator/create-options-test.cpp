#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>

#include "create_options.hpp"
#include "types/types.hpp"

namespace swarm::initiator {
namespace {

class TempModelFile {
   public:
    TempModelFile() {
        const auto unique = std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
        path_ = std::filesystem::temp_directory_path() / ("swarm-create-options-" + unique + ".gguf");
        std::ofstream{path_, std::ios::binary}.close();
    }

    ~TempModelFile() {
        std::error_code error;
        std::filesystem::remove(path_, error);
    }

    TempModelFile(const TempModelFile&) = delete;
    TempModelFile& operator=(const TempModelFile&) = delete;
    TempModelFile(TempModelFile&&) = delete;
    TempModelFile& operator=(TempModelFile&&) = delete;

    [[nodiscard]] const std::filesystem::path& path() const { return path_; }

   private:
    std::filesystem::path path_;
};

constexpr std::uint64_t kAvailable = 8 * types::kGib;

CreateResult validate(std::string_view model, std::string_view memory,
                      std::optional<std::string_view> port = std::nullopt, std::uint64_t available = kAvailable) {
    return validate_create_options({.model = model, .memory = memory, .port = port}, available);
}

TEST(CreateOptionsTest, RejectsMissingModel) {
    const auto result = validate("", "8");
    ASSERT_TRUE(std::holds_alternative<std::string>(result));
    EXPECT_EQ(std::get<std::string>(result), "Параметр --model: не указан путь к файлу модели");
}

TEST(CreateOptionsTest, RejectsMissingAndUnreadableModel) {
    const auto missing = std::filesystem::temp_directory_path() / "swarm-create-options-missing.gguf";
    const auto result = validate(missing.string(), "8");
    ASSERT_TRUE(std::holds_alternative<std::string>(result));
    EXPECT_EQ(std::get<std::string>(result), "Параметр --model: файл не найден или недоступен для чтения");

    const auto directory = validate(std::filesystem::temp_directory_path().string(), "8");
    ASSERT_TRUE(std::holds_alternative<std::string>(directory));
    EXPECT_EQ(std::get<std::string>(directory), "Параметр --model: файл не найден или недоступен для чтения");
}

TEST(CreateOptionsTest, RejectsTooLongModelPath) {
    const std::string long_path(256, 'a');
    const auto result = validate(long_path, "8");
    ASSERT_TRUE(std::holds_alternative<std::string>(result));
    EXPECT_EQ(std::get<std::string>(result), "Параметр --model: путь должен содержать не более 255 символов");
}

TEST(CreateOptionsTest, AcceptsValidModelWithDefaultPort) {
    const TempModelFile model;
    const auto result = validate(model.path().string(), "2");
    ASSERT_TRUE(std::holds_alternative<CreateOptions>(result));
    const auto& options = std::get<CreateOptions>(result);
    EXPECT_EQ(options.model_path, model.path());
    EXPECT_EQ(options.memory_gib, 2U);
    EXPECT_EQ(options.port, 1042);
}

TEST(CreateOptionsTest, RejectsInvalidMemoryValues) {
    const TempModelFile model;
    const std::string path = model.path().string();
    for (const std::string_view memory : {"", "0", "1", "-1", "abc", "1000", "9999"}) {
        SCOPED_TRACE(memory);
        const auto result = validate(path, memory);
        ASSERT_TRUE(std::holds_alternative<std::string>(result));
        EXPECT_EQ(std::get<std::string>(result), "Параметр --memory: требуется целое число от 2 до 999");
    }
}

TEST(CreateOptionsTest, AcceptsMemoryBounds) {
    const TempModelFile model;
    const std::string path = model.path().string();
    constexpr std::uint64_t kLargeAvailable = 1024 * types::kGib;

    for (const std::string_view memory : {"2", "999"}) {
        SCOPED_TRACE(memory);
        const auto result = validate(path, memory, std::nullopt, kLargeAvailable);
        ASSERT_TRUE(std::holds_alternative<CreateOptions>(result));
        EXPECT_EQ(std::get<CreateOptions>(result).memory_gib,
                  static_cast<unsigned int>(std::stoul(std::string{memory})));
    }
}

TEST(CreateOptionsTest, RejectsInsufficientRam) {
    const TempModelFile model;
    const auto result = validate(model.path().string(), "2", std::nullopt, types::kGib);
    ASSERT_TRUE(std::holds_alternative<std::string>(result));
    EXPECT_EQ(std::get<std::string>(result), "Свободно 1 ГБ, указано 2 ГБ. Укажите не больше 1");
}

TEST(CreateOptionsTest, RejectsInvalidPortValues) {
    const TempModelFile model;
    const std::string path = model.path().string();
    for (const std::string_view port : {"", "0", "1023", "65536", "abc", "100000"}) {
        SCOPED_TRACE(port);
        const auto result = validate(path, "2", port);
        ASSERT_TRUE(std::holds_alternative<std::string>(result));
        EXPECT_EQ(std::get<std::string>(result), "Параметр --port: требуется целое число от 1024 до 65535");
    }
}

TEST(CreateOptionsTest, AcceptsPortBounds) {
    const TempModelFile model;
    const std::string path = model.path().string();
    for (const auto& [port_text, expected] :
         {std::pair{"1024", std::uint16_t{1024}}, std::pair{"65535", std::uint16_t{65535}}}) {
        const auto result = validate(path, "2", port_text);
        ASSERT_TRUE(std::holds_alternative<CreateOptions>(result));
        EXPECT_EQ(std::get<CreateOptions>(result).port, expected);
    }
}

}  // namespace
}  // namespace swarm::initiator
