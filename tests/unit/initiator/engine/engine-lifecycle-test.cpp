#include <gtest/gtest.h>

#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/redirect_error.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <chrono>
#include <exception>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <thread>

#include "engine/engine.hpp"
#include "loop/event_loop.hpp"
#include "net/http_server.hpp"

namespace swarm::initiator::engine {
namespace {

using std::chrono::milliseconds;
using std::chrono::seconds;

// Creates an executable shell script that runs `body` and exits.
std::filesystem::path create_fake_script(const std::string& body) {
    auto path =
        std::filesystem::temp_directory_path() / ("engine-fake-" + std::to_string(std::random_device{}()) + ".sh");
    {
        std::ofstream out{path};
        out << "#!/bin/sh\n" << body << "\n";
    }
    std::filesystem::permissions(path, std::filesystem::perms::owner_read | std::filesystem::perms::owner_write |
                                           std::filesystem::perms::owner_exec);
    return path;
}

TEST(EngineLifecycle, StartAndStopWithSleepingProcess) {
    EventLoop loop{[](const Event&) {}};
    Engine engine{loop, create_fake_script("exec sleep 1000")};

    LaunchConfig config;
    config.model_path = "/does-not-matter.gguf";

    ASSERT_TRUE(engine.start(config).has_value());
    EXPECT_EQ(engine.status().rpc_state, types::RpcState::Starting);

    std::exception_ptr failure;
    bool done = false;

    boost::asio::co_spawn(
        loop.ioc(),
        [&]() -> boost::asio::awaitable<void> {
            co_await engine.stop();
            EXPECT_EQ(engine.status().rpc_state, types::RpcState::Stopped);
            done = true;
            loop.stop();
        },
        [&failure](std::exception_ptr e) { failure = std::move(e); });

    loop.run();
    ASSERT_FALSE(failure);
    ASSERT_TRUE(done);
}

TEST(EngineLifecycle, StartTwiceReturnsAlreadyRunning) {
    EventLoop loop{[](const Event&) {}};
    Engine engine{loop, create_fake_script("exec sleep 1000")};

    LaunchConfig config;
    config.model_path = "/does-not-matter.gguf";

    ASSERT_TRUE(engine.start(config).has_value());
    const auto second = engine.start(config);
    EXPECT_FALSE(second.has_value());
    if (!second.has_value()) {
        EXPECT_EQ(second.error(), EngineError::AlreadyRunning);
    }

    std::exception_ptr failure;
    bool done = false;
    boost::asio::co_spawn(
        loop.ioc(),
        [&]() -> boost::asio::awaitable<void> {
            co_await engine.stop();
            done = true;
            loop.stop();
        },
        [&failure](std::exception_ptr e) { failure = std::move(e); });

    loop.run();
    ASSERT_FALSE(failure);
    ASSERT_TRUE(done);
}

TEST(EngineLifecycle, StopBeforeStartIsNoOp) {
    EventLoop loop{[](const Event&) {}};
    Engine engine{loop, create_fake_script("exec sleep 1000")};

    EXPECT_EQ(engine.status().rpc_state, types::RpcState::Absent);

    std::exception_ptr failure;
    bool done = false;
    boost::asio::co_spawn(
        loop.ioc(),
        [&]() -> boost::asio::awaitable<void> {
            co_await engine.stop();  // must not throw
            EXPECT_EQ(engine.status().rpc_state, types::RpcState::Absent);
            done = true;
            loop.stop();
        },
        [&failure](std::exception_ptr e) { failure = std::move(e); });

    loop.run();
    ASSERT_FALSE(failure);
    ASSERT_TRUE(done);
}

TEST(EngineLifecycle, StartWithBadExecutableReturnsSpawnFailed) {
    EventLoop loop{[](const Event&) {}};
    Engine engine{loop, "/nonexistent/path/to/llama-server"};

    LaunchConfig config;
    config.model_path = "/m.gguf";

    const auto r = engine.start(config);
    EXPECT_FALSE(r.has_value());
    if (!r.has_value()) {
        EXPECT_EQ(r.error(), EngineError::SpawnFailed);
    }
}

TEST(EngineLifecycle, WaitReadyTimesOutWithoutHttpServer) {
    EventLoop loop{[](const Event&) {}};
    Engine engine{loop, create_fake_script("exec sleep 1000")};

    LaunchConfig config;
    config.model_path = "/m.gguf";
    config.port = 59999;  // nothing listening

    ASSERT_TRUE(engine.start(config).has_value());

    std::exception_ptr failure;
    bool done = false;

    boost::asio::co_spawn(
        loop.ioc(),
        [&]() -> boost::asio::awaitable<void> {
            const auto wr = co_await engine.wait_ready(milliseconds{200});
            EXPECT_FALSE(wr.has_value());
            if (!wr.has_value()) {
                EXPECT_EQ(wr.error(), EngineError::ReadyTimeout);
            }
            // Timeout is not a crash — process is still starting.
            EXPECT_EQ(engine.status().rpc_state, types::RpcState::Starting);
            co_await engine.stop();
            done = true;
            loop.stop();
        },
        [&failure](std::exception_ptr e) { failure = std::move(e); });

    loop.run();
    ASSERT_FALSE(failure);
    ASSERT_TRUE(done);
}

TEST(EngineLifecycle, WaitReadySucceedsWithInTestHttpServer) {
    // In-test /health server on ephemeral port.
    boost::asio::io_context http_io;
    net::HttpServer http{http_io, net::ServerConfig{.bind = {"127.0.0.1", 0}}};
    http.get("/health", [](const net::Request&, net::ResponseWriter& w) -> boost::asio::awaitable<void> {
        co_await w.send(net::Response::json(R"({"status":"ok"})"));
    });
    http.bind();
    http.start();
    const auto port = http.local_endpoint().port;
    std::thread http_thread{[&] { http_io.run(); }};

    EventLoop loop{[](const Event&) {}};
    Engine engine{loop, create_fake_script("exec sleep 1000")};

    LaunchConfig config;
    config.model_path = "/m.gguf";
    config.port = port;

    ASSERT_TRUE(engine.start(config).has_value());

    std::exception_ptr failure;
    bool done = false;

    boost::asio::co_spawn(
        loop.ioc(),
        [&]() -> boost::asio::awaitable<void> {
            const auto wr = co_await engine.wait_ready(seconds{5});
            EXPECT_TRUE(wr.has_value()) << "wait_ready failed";
            if (wr.has_value()) {
                EXPECT_EQ(engine.status().rpc_state, types::RpcState::Running);
            }
            co_await engine.stop();
            EXPECT_EQ(engine.status().rpc_state, types::RpcState::Stopped);
            done = true;
            loop.stop();
        },
        [&failure](std::exception_ptr e) { failure = std::move(e); });

    loop.run();

    http_io.stop();
    http_thread.join();

    ASSERT_FALSE(failure);
    ASSERT_TRUE(done);
}

TEST(EngineLifecycle, WaitReadyReportsProcessCrash) {
    EventLoop loop{[](const Event&) {}};
    Engine engine{loop, create_fake_script("kill -9 $$")};  // self-SIGKILL

    LaunchConfig config;
    config.model_path = "/m.gguf";
    config.port = 59998;  // nothing listening

    ASSERT_TRUE(engine.start(config).has_value());

    std::exception_ptr failure;
    bool done = false;

    boost::asio::co_spawn(
        loop.ioc(),
        [&]() -> boost::asio::awaitable<void> {
            const auto wr = co_await engine.wait_ready(seconds{2});
            EXPECT_FALSE(wr.has_value());
            if (!wr.has_value()) {
                EXPECT_EQ(wr.error(), EngineError::ProcessKilled);
            }
            EXPECT_EQ(engine.status().rpc_state, types::RpcState::Failed);
            EXPECT_TRUE(engine.status().last_error.has_value());
            if (engine.status().last_error.has_value()) {
                EXPECT_EQ(*engine.status().last_error, EngineError::ProcessKilled);
            }
            done = true;
            loop.stop();
        },
        [&failure](std::exception_ptr e) { failure = std::move(e); });

    loop.run();
    ASSERT_FALSE(failure);
    ASSERT_TRUE(done);
}

TEST(EngineLifecycle, WaitReadyRespectsDeadlineWhenHealthHangs) {
    boost::asio::io_context http_io;
    net::HttpServer server{http_io, net::ServerConfig{.bind = {"127.0.0.1", 0}}};
    server.get("/health", [](const net::Request&, net::ResponseWriter&) -> boost::asio::awaitable<void> {
        boost::asio::steady_timer timer{co_await boost::asio::this_coro::executor};
        timer.expires_after(std::chrono::seconds{300});
        boost::system::error_code ec;
        co_await timer.async_wait(boost::asio::redirect_error(boost::asio::use_awaitable, ec));
        co_return;
    });
    server.bind();
    server.start();
    const auto port = server.local_endpoint().port;
    std::thread http_thread{[&] { http_io.run(); }};

    EventLoop loop{[](const Event&) {}};
    Engine engine{loop, create_fake_script("exec sleep 1000")};
    LaunchConfig config;
    config.model_path = "/m.gguf";
    config.port = port;
    ASSERT_TRUE(engine.start(config).has_value());

    std::exception_ptr failure;
    bool done = false;
    std::chrono::milliseconds elapsed{0};

    boost::asio::co_spawn(
        loop.ioc(),
        [&]() -> boost::asio::awaitable<void> {
            const auto t0 = std::chrono::steady_clock::now();
            const auto wr = co_await engine.wait_ready(std::chrono::milliseconds{2000});
            elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0);
            EXPECT_FALSE(wr.has_value());
            if (!wr.has_value()) {
                EXPECT_EQ(wr.error(), EngineError::ReadyTimeout);
            }
            done = true;
            loop.stop();
        },
        [&failure](std::exception_ptr e) { failure = std::move(e); });

    // Timeout: if loop.run() does not complete within 5 seconds, consider it a failure.
    std::thread watchdog{[&] {
        std::this_thread::sleep_for(std::chrono::seconds{5});
        if (!done) {
            loop.stop();
        }
    }};

    loop.run();
    watchdog.join();
    http_io.stop();
    http_thread.join();

    ASSERT_FALSE(failure);
    ASSERT_TRUE(done) << "Test timed out — wait_ready did not respect deadline";
    EXPECT_LE(elapsed.count(), 3000) << "wait_ready took " << elapsed.count() << " ms; expected ~2000 ms";
}

}  // namespace
}  // namespace swarm::initiator::engine