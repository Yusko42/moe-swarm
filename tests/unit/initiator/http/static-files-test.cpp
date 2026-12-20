#include <gtest/gtest.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>

#include "http/static_files.hpp"

namespace swarm::initiator::http {
namespace {

void set_env_var(const char* name, const std::string& value) {
#ifdef _WIN32
    _putenv_s(name, value.c_str());
#else
    if (value.empty()) {
        unsetenv(name);
    } else {
        setenv(name, value.c_str(), 1);
    }
#endif
}

std::optional<std::string> get_env_var(const char* name) {
    const char* value = std::getenv(name);
    if (value == nullptr) {
        return std::nullopt;
    }
    return std::string{value};
}

class StaticFilesTest : public ::testing::Test {
   protected:
    void SetUp() override {
        const auto* info = ::testing::UnitTest::GetInstance()->current_test_info();
        const std::string suffix = info != nullptr ? std::string{info->name()} : std::string{"default"};
        root_ = std::filesystem::temp_directory_path() / ("swarm-static-test-root-" + suffix);
        std::error_code remove_ec;
        std::filesystem::remove_all(root_, remove_ec);
        std::filesystem::create_directories(root_ / "assets");
        std::ofstream{root_ / "index.html"} << "<html></html>";
        std::ofstream{root_ / "assets" / "app.js"} << "console.log(1);";
        std::ofstream{root_ / ".secret"} << "x";
    }

    void TearDown() override { std::filesystem::remove_all(root_); }

    std::filesystem::path root_;
};

TEST_F(StaticFilesTest, ResolvesIndexAndAssetsAndMime) {
    StaticFiles files{StaticOptions{.root = root_}};
    ASSERT_TRUE(files.available());
    const auto index = files.resolve("/");
    ASSERT_TRUE(index.has_value());
    EXPECT_EQ(index->filename(), "index.html");
    const auto asset = files.resolve("/assets/app.js");
    ASSERT_TRUE(asset.has_value());
    EXPECT_EQ(StaticFiles::mime_type(*asset), "text/javascript; charset=utf-8");
    EXPECT_EQ(StaticFiles::mime_type("index.html"), "text/html; charset=utf-8");
    EXPECT_EQ(StaticFiles::mime_type("data.bin"), "application/octet-stream");
}

TEST_F(StaticFilesTest, RejectsTraversalDotFilesAndMissingRoot) {
    StaticFiles files{StaticOptions{.root = root_}};
    ASSERT_TRUE(files.available());
    EXPECT_FALSE(files.resolve("/../index.html").has_value());
    EXPECT_FALSE(files.resolve("/assets/../index.html").has_value());
    EXPECT_FALSE(files.resolve("/.secret").has_value());
    EXPECT_FALSE(files.resolve("/missing.txt").has_value());

    StaticFiles missing{StaticOptions{.root = root_ / "absent"}};
    EXPECT_FALSE(missing.available());
    EXPECT_FALSE(missing.resolve("/").has_value());
}

TEST_F(StaticFilesTest, PrefersViteBuildAndSkipsSourceIndex) {
    const auto ui = root_ / "ui";
    const auto dist = root_ / "web" / "dist";
    std::filesystem::create_directories(ui / "src");
    std::filesystem::create_directories(ui / "dist");
    std::filesystem::create_directories(dist);
    std::ofstream{ui / "index.html"} << R"(<script type="module" src="/src/main.ts"></script>)";
    std::ofstream{ui / "src" / "main.ts"} << "import 'vue'";
    EXPECT_FALSE(find_ui_root(root_).has_value());

    std::ofstream{ui / "dist" / "index.html"} << "legacy";
    EXPECT_EQ(find_ui_root(root_), ui / "dist");
    std::ofstream{dist / "index.html"} << "vite";
    EXPECT_EQ(find_ui_root(root_), dist);
}

TEST_F(StaticFilesTest, AcceptsPackagedUiAndPrefersNestedBuild) {
    const auto ui = root_ / "ui";
    std::filesystem::create_directories(ui / "dist");
    std::ofstream{ui / "index.html"} << "packaged";
    EXPECT_EQ(find_ui_root(root_), ui);
    std::ofstream{ui / "dist" / "index.html"} << "nested";
    EXPECT_EQ(find_ui_root(root_), ui / "dist");
}

TEST_F(StaticFilesTest, DefaultUiOptionsHonorsEnvironmentOverride) {
    const auto previous = get_env_var("SWARM_UI_DIR");
    set_env_var("SWARM_UI_DIR", root_.string());
    const auto options = default_ui_options();
    if (previous.has_value()) {
        set_env_var("SWARM_UI_DIR", *previous);
    } else {
        set_env_var("SWARM_UI_DIR", "");
    }
    EXPECT_EQ(options.root, root_);
    EXPECT_TRUE(options.enabled);
}

}  // namespace

}  // namespace swarm::initiator::http
