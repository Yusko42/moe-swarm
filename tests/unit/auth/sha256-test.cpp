#include "auth/sha256.hpp"

#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace swarm::auth {
namespace {
class AuthShaTest : public ::testing::Test {
   protected:
    void SetUp() override {
        auto pattern = (std::filesystem::temp_directory_path() / "swarm-auth-XXXXXX").string();
        ASSERT_NE(::mkdtemp(pattern.data()), nullptr);
        directory = pattern;
    }
    void TearDown() override {
        std::error_code error;
        std::filesystem::remove_all(directory, error);
        EXPECT_FALSE(error);
    }
    std::filesystem::path directory;
};

TEST(AuthShaVectorsTest, MatchesPublishedSha256Vectors) {
    EXPECT_EQ(sha256_hex(sha256({})), "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    const std::string abc = "abc";
    const std::vector<std::uint8_t> bytes(abc.begin(), abc.end());
    EXPECT_EQ(sha256_hex(sha256(bytes)), "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    const std::vector<std::uint8_t> million(1000000, 'a');
    EXPECT_EQ(sha256_hex(sha256(million)), "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
}

TEST_F(AuthShaTest, HashesBinaryFilesAcrossPaddingAndReadBlockBoundaries) {
    struct Case {
        std::size_t size;
        std::string_view expected;
    };
    // Эталонные хэши получены независимой реализацией hashlib, данные: i % 251.
    const std::array cases{
        Case{.size = 0, .expected = "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"},
        Case{.size = 1, .expected = "6e340b9cffb37a989ca544e6bb780a2c78901d3fb33738768511a30617afa01d"},
        Case{.size = 55, .expected = "463eb28e72f82e0a96c0a4cc53690c571281131f672aa229e0d45ae59b598b59"},
        Case{.size = 56, .expected = "da2ae4d6b36748f2a318f23e7ab1dfdf45acdc9d049bd80e59de82a60895f562"},
        Case{.size = 63, .expected = "29af2686fd53374a36b0846694cc342177e428d1647515f078784d69cdb9e488"},
        Case{.size = 64, .expected = "fdeab9acf3710362bd2658cdc9a29e8f9c757fcf9811603a8c447cd1d9151108"},
        Case{.size = 65, .expected = "4bfd2c8b6f1eec7a2afeb48b934ee4b2694182027e6d0fc075074f2fabb31781"},
        Case{.size = 65535, .expected = "dda402a2c028f0cbbdbc5c6ebae965eed9c75f71236e7022b0386d3455d5ae2f"},
        Case{.size = 65536, .expected = "4b640d85ab3ba30fd02c9fc9db4a8928f416322ad27022ea58a65aaee68a4df2"},
        Case{.size = 65537, .expected = "237356e18b503616912abb8ffaed3a72591e397d4ac294c4637917d48a3f529d"},
        Case{.size = 131072, .expected = "feb1e4409d009e0ec502eaabe321f86b5197a881e9b765252ec8a75d6957596d"},
    };
    const auto path = directory / "binary";
    for (const auto& test : cases) {
        SCOPED_TRACE(test.size);
        std::vector<std::uint8_t> data(test.size);
        for (std::size_t i = 0; i < data.size(); ++i) data[i] = static_cast<std::uint8_t>(i % 251);
        {
            std::ofstream output(path, std::ios::binary);
            output.exceptions(std::ios::badbit | std::ios::failbit);
            for (const auto value : data) output.put(static_cast<char>(value));
        }
        EXPECT_EQ(sha256_hex(sha256(data)), test.expected);
        EXPECT_EQ(sha256_hex(sha256_file(path)), test.expected);
    }
}

TEST_F(AuthShaTest, ReportsMissingFileAndReadFailure) {
    EXPECT_THROW(static_cast<void>(sha256_file(directory / "missing")), std::runtime_error);
    std::ifstream input(directory, std::ios::binary);
    ASSERT_TRUE(input.is_open());
    EXPECT_THROW(static_cast<void>(sha256_file(directory)), std::runtime_error);
}

TEST(AuthShaVectorsTest, HexEncodingPreservesLeadingZeroesAndUsesLowercase) {
    Sha256Digest digest{};
    digest.front() = 0x0a;
    digest.back() = 0xff;
    EXPECT_EQ(sha256_hex(digest), "0a" + std::string(60, '0') + "ff");
}
}  // namespace
}  // namespace swarm::auth
