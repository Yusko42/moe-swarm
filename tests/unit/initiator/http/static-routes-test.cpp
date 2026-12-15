#include <gtest/gtest.h>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <system_error>
#include <thread>

#include "http/backend.hpp"
#include "http/http_application.hpp"
#include "http/http_server.hpp"
#include "http/stubs.hpp"
#include "http_test_client.hpp"
#include "loop/event_loop.hpp"

namespace swarm::initiator::http {
namespace {

using test::send_request;
using test::beast_http::verb;

class StaticRoutesTest : public ::testing::Test {
   protected:
    void SetUp() override {
        const auto* info = ::testing::UnitTest::GetInstance()->current_test_info();
        const std::string suffix = info != nullptr ? std::string{info->name()} : std::string{"default"};
        root_ = std::filesystem::temp_directory_path() / ("swarm-http-static-routes-" + suffix);
        std::error_code remove_ec;
        std::filesystem::remove_all(root_, remove_ec);
        std::filesystem::create_directories(root_ / "assets" / "nested");
        {
            std::ofstream{root_ / "index.html"} << "<html>ui</html>";
            std::ofstream{root_ / "assets" / "app.js"} << "console.log(1);";
            std::ofstream{root_ / "assets" / "nested" / "img.png", std::ios::binary} << "PNGDATA";
            std::ofstream{root_ / "assets" / ".secret"} << "secret";
            std::ofstream{root_ / "outside.txt"} << "outside";
        }
        std::error_code ec;
        std::filesystem::permissions(root_ / "outside.txt", std::filesystem::perms::owner_read,
                                     std::filesystem::perm_options::add, ec);

        dependencies_ = make_default_dependencies();
        loop_ = std::make_unique<EventLoop>(make_event_dispatcher(dependencies_));
        server_ = std::make_unique<HttpServer>(*loop_, 0, StaticOptions{.root = root_, .enabled = true});
        ASSERT_TRUE(server_->bind());
        worker_ = std::thread{[this] { loop_->run(); }};
    }

    void TearDown() override {
        loop_->stop();
        if (worker_.joinable()) {
            worker_.join();
        }
        server_.reset();
        loop_.reset();
        std::filesystem::remove_all(root_);
    }

    [[nodiscard]] std::uint16_t port() const { return static_cast<std::uint16_t>(server_->port()); }

    [[nodiscard]] test::Received get(const std::string& target) { return send_request(port(), verb::get, target); }

    [[nodiscard]] test::Received post(const std::string& target, const std::string& body = {}) {
        return send_request(port(), verb::post, target, body, {{"Content-Type", "application/json"}});
    }

    std::filesystem::path root_;
    HttpDependencies dependencies_;
    std::unique_ptr<EventLoop> loop_;
    std::unique_ptr<HttpServer> server_;
    std::thread worker_;
};

TEST_F(StaticRoutesTest, ServesIndexAndAssetsWithHeaders) {
    const auto index = get("/");
    ASSERT_EQ(index.status, 200);
    EXPECT_EQ(index.body, "<html>ui</html>");
    EXPECT_EQ(index.content_type(), "text/html; charset=utf-8");
    EXPECT_EQ(index.header("x-content-type-options"), "nosniff");
    EXPECT_EQ(index.header("cache-control"), "no-cache");

    const auto index_explicit = get("/index.html");
    ASSERT_EQ(index_explicit.status, 200);
    EXPECT_EQ(index_explicit.body, "<html>ui</html>");

    const auto script = get("/assets/app.js");
    ASSERT_EQ(script.status, 200);
    EXPECT_EQ(script.body, "console.log(1);");
    EXPECT_EQ(script.content_type(), "text/javascript; charset=utf-8");
    EXPECT_EQ(script.header("x-content-type-options"), "nosniff");
    EXPECT_EQ(script.header("cache-control"), "public, max-age=31536000, immutable");

    const auto image = get("/assets/nested/img.png");
    ASSERT_EQ(image.status, 200);
    EXPECT_EQ(image.body, "PNGDATA");
    EXPECT_EQ(image.content_type(), "image/png");
}

TEST_F(StaticRoutesTest, RejectsMissingDotFilesTraversalAndMethods) {
    EXPECT_EQ(get("/assets/missing.js").status, 404);
    EXPECT_EQ(get("/assets/.secret").status, 404);
    EXPECT_EQ(get("/favicon.ico").status, 404);

    const auto traversal = get("/assets/%2e%2e/outside.txt");
    EXPECT_NE(traversal.status, 200);
    EXPECT_EQ(traversal.body.find("outside"), std::string::npos);
    EXPECT_EQ(get("/assets/%2e%2e%2foutside.txt").status != 200, true);

    const auto post_script = post("/assets/app.js");
    EXPECT_EQ(post_script.status, 405);
    EXPECT_EQ(post_script.header("allow"), "GET");
    const auto post_index = post("/index.html");
    EXPECT_EQ(post_index.status, 405);

    const auto outside = root_.parent_path() / (root_.filename().string() + "-outside.txt");
    std::ofstream{outside} << "outside";
    std::error_code ec;
    std::filesystem::create_symlink(outside, root_ / "assets" / "link.txt", ec);
    if (!ec) {
        const auto symlink = get("/assets/link.txt");
        EXPECT_EQ(symlink.status, 404);
        EXPECT_EQ(symlink.body.find("outside"), std::string::npos);
    }
    std::filesystem::remove(outside, ec);
}

TEST_F(StaticRoutesTest, MissingRootReturns404WithoutBreakingApi) {
    const auto missing_root = root_ / "missing";
    {
        HttpServer second{*loop_, 0, StaticOptions{.root = missing_root, .enabled = true}};
        ASSERT_TRUE(second.bind());

        const auto index = send_request(static_cast<std::uint16_t>(second.port()), verb::get, "/");
        EXPECT_EQ(index.status, 404);
        const auto state = send_request(static_cast<std::uint16_t>(second.port()), verb::get, "/api/v1/state");
        EXPECT_EQ(state.status, 200);

        // HttpServer must be destroyed with the loop stopped; TearDown would
        // otherwise join the worker only after this local object is gone.
        loop_->stop();
        if (worker_.joinable()) {
            worker_.join();
        }
    }
}

TEST_F(StaticRoutesTest, ApiRoutesAreNotShadowedByStatic) {
    const auto state = get("/api/v1/state");
    EXPECT_EQ(state.status, 200);
    const auto unknown_api = get("/api/v1/unknown");
    EXPECT_EQ(unknown_api.status, 404);
    EXPECT_NE(unknown_api.body.find("protocol_error"), std::string::npos);
}

}  // namespace

}  // namespace swarm::initiator::http
