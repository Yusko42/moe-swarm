#include <gtest/gtest.h>

#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/redirect_error.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "engine/engine.hpp"
#include "loop/event_loop.hpp"
#include "process/process.hpp"
#include "types/types.hpp"

using namespace std::chrono_literals;

namespace {

std::filesystem::path find_emulator_script() {
    std::filesystem::path path(EMULATOR_SCRIPT_PATH);
    if (std::filesystem::exists(path)) {
        return std::filesystem::absolute(path);
    }
    throw std::runtime_error("Cannot find engine_emulator/engine.py at " + path.string());
}

std::filesystem::path create_emulator_wrapper(const std::filesystem::path& emulator_script, int port,
                                              const std::string& scenario) {
    auto path = std::filesystem::temp_directory_path() /
                ("engine-emulator-wrapper-" + scenario + "-" + std::to_string(std::random_device{}()) + ".sh");
    {
        std::ofstream out(path.string());
        out << "#!/bin/sh\n";
        // We intentionally do NOT pass "$@" (llama-server flags from build_args).
        // The emulator only understands --scenario and --port; strict argparse
        // will fail with an error upon seeing unknown flags like -m or -ngl
        // that were intended dor llama-server.
        out << "exec " << PYTHON_EXECUTABLE << " " << emulator_script.string() << " --scenario " << scenario
            << " --port " << port << "\n";
    }
    std::filesystem::permissions(path, std::filesystem::perms::owner_read | std::filesystem::perms::owner_write |
                                           std::filesystem::perms::owner_exec);
    return path;
}

class EngineEmulatorTest : public ::testing::Test {
   protected:
    void SetUp() override { emulator_script_ = find_emulator_script(); }

    std::filesystem::path emulator_script_;
};

struct CallbackRecorder {
    std::vector<std::string> tokens;
    std::vector<swarm::initiator::dispatcher::EngineStartedInfo> started;
    std::vector<swarm::initiator::dispatcher::GenerationDone> done;
    std::vector<swarm::initiator::dispatcher::GenerationFailure> errors;

    swarm::initiator::dispatcher::GenerationCallbacks make_callbacks() {
        return swarm::initiator::dispatcher::GenerationCallbacks{
            .on_started = [this](swarm::initiator::dispatcher::EngineStartedInfo info) { started.push_back(info); },
            .on_token = [this](std::string text) { tokens.push_back(std::move(text)); },
            .on_done = [this](swarm::initiator::dispatcher::GenerationDone d) { done.push_back(std::move(d)); },
            .on_error = [this](swarm::initiator::dispatcher::GenerationFailure e) { errors.push_back(std::move(e)); },
        };
    }
};

TEST_F(EngineEmulatorTest, NormalScenario) {
    using namespace std::chrono_literals;

    // Start emulator wrapper (fake script that launches the Python emulator)
    const auto wrapper = create_emulator_wrapper(emulator_script_, 18080, "normal");

    swarm::initiator::EventLoop loop{[](const swarm::initiator::Event&) {}};
    swarm::initiator::engine::Engine engine{loop, wrapper};

    swarm::initiator::engine::LaunchConfig config;
    config.model_path = "/test/model.gguf";
    config.host = "127.0.0.1";
    config.port = 18080;

    std::exception_ptr failure;
    bool done = false;
    CallbackRecorder recorder;

    boost::asio::co_spawn(
        loop.ioc(),
        [&]() -> boost::asio::awaitable<void> {
            const auto start_result = engine.start(config);
            if (!start_result.has_value()) {
                done = true;
                loop.stop();
                co_return;
            }

            const auto ready = co_await engine.wait_ready(10s);
            if (!ready.has_value()) {
                co_await engine.stop();
                done = true;
                loop.stop();
                co_return;
            }

            swarm::initiator::dispatcher::GenerationRequest req;
            req.request_id = swarm::types::RequestId{};
            req.payload = std::make_shared<const nlohmann::json>(nlohmann::json{
                {"messages", nlohmann::json::array({nlohmann::json{{"role", "user"}, {"content", "hello"}}})}});

            auto handle = engine.start_generation(req, recorder.make_callbacks());
            if (!handle) {
                co_await engine.stop();
                done = true;
                loop.stop();
                co_return;
            }

            // Wait for generation to complete
            boost::asio::steady_timer timer{loop.ioc()};
            timer.expires_after(5s);
            co_await timer.async_wait(boost::asio::use_awaitable);

            co_await engine.stop();
            done = true;
            loop.stop();
        },
        [&failure](std::exception_ptr e) { failure = std::move(e); });

    loop.run();

    EXPECT_FALSE(failure);
    EXPECT_TRUE(done);
    // start_generation is implemented, callbacks should be triggered by the emulator
}

TEST_F(EngineEmulatorTest, NeverReadyScenario) {
    using namespace std::chrono_literals;

    // Engine will spawn this wrapper, which in turn spawns the Python emulator
    const auto wrapper = create_emulator_wrapper(emulator_script_, 18081, "never_ready");

    swarm::initiator::EventLoop loop{[](const swarm::initiator::Event&) {}};
    swarm::initiator::engine::Engine engine{loop, wrapper};

    swarm::initiator::engine::LaunchConfig config;
    config.model_path = "/test/model.gguf";
    config.host = "127.0.0.1";
    config.port = 18081;

    std::exception_ptr failure;
    bool done = false;
    bool wait_ready_failed = false;

    boost::asio::co_spawn(
        loop.ioc(),
        [&]() -> boost::asio::awaitable<void> {
            const auto start_result = engine.start(config);
            if (!start_result.has_value()) {
                // Ensure loop stops even if start fails (prevents hanging)
                done = true;
                loop.stop();
                co_return;
            }

            const auto ready = co_await engine.wait_ready(2s);
            if (!ready.has_value()) {
                wait_ready_failed = true;  // This is the expected outcome
            }

            co_await engine.stop();
            done = true;
            loop.stop();
        },
        [&failure](std::exception_ptr e) { failure = std::move(e); });

    loop.run();

    EXPECT_FALSE(failure);
    EXPECT_TRUE(done);
    EXPECT_TRUE(wait_ready_failed);
}

TEST_F(EngineEmulatorTest, CrashAfterKScenario) {
    using namespace std::chrono_literals;

    const auto wrapper = create_emulator_wrapper(emulator_script_, 18082, "crash_after_k");

    swarm::initiator::EventLoop loop{[](const swarm::initiator::Event&) {}};
    swarm::initiator::engine::Engine engine{loop, wrapper};

    swarm::initiator::engine::LaunchConfig config;
    config.model_path = "/test/model.gguf";
    config.host = "127.0.0.1";
    config.port = 18082;

    struct CrashRecorder {
        std::atomic<bool> error_received{false};
        std::atomic<int> last_error_code{-1};

        swarm::initiator::dispatcher::GenerationCallbacks make_callbacks() {
            return swarm::initiator::dispatcher::GenerationCallbacks{
                .on_started = [](swarm::initiator::dispatcher::EngineStartedInfo) {},
                .on_token = [](const std::string&) {},
                .on_done = [](const swarm::initiator::dispatcher::GenerationDone&) {},
                .on_error =
                    [this](const swarm::initiator::dispatcher::GenerationFailure& f) {
                        last_error_code = static_cast<int>(f.code);
                        error_received = true;
                    },
            };
        }
    } recorder;

    std::exception_ptr failure;
    bool done = false;
    bool engine_crashed = false;

    boost::asio::co_spawn(
        loop.ioc(),
        [&]() -> boost::asio::awaitable<void> {
            const auto start_result = engine.start(config);
            if (!start_result.has_value()) {
                done = true;
                loop.stop();
                co_return;
            }

            const auto ready = co_await engine.wait_ready(10s);
            if (!ready.has_value()) {
                done = true;
                loop.stop();
                co_return;
            }

            swarm::initiator::dispatcher::GenerationRequest req;
            req.request_id = swarm::types::RequestId{};
            req.payload = std::make_shared<const nlohmann::json>(nlohmann::json{
                {"messages", nlohmann::json::array({nlohmann::json{{"role", "user"}, {"content", "hello"}}})}});

            auto handle = engine.start_generation(req, recorder.make_callbacks());

            // Wait for the error callback or timeout.
            for (int i = 0; i < 500 && !recorder.error_received; ++i) {
                boost::asio::steady_timer t{loop.ioc()};
                t.expires_after(10ms);
                boost::system::error_code ec;
                co_await t.async_wait(boost::asio::redirect_error(boost::asio::use_awaitable, ec));
            }

            const auto status = engine.status();
            if (status.rpc_state == swarm::types::RpcState::Failed) {
                engine_crashed = true;
            }

            co_await engine.stop();
            done = true;
            loop.stop();
        },
        [&failure](std::exception_ptr e) { failure = std::move(e); });

    loop.run();

    EXPECT_FALSE(failure);
    EXPECT_TRUE(done);
    EXPECT_TRUE(engine_crashed);
    EXPECT_TRUE(recorder.error_received.load());
    const auto code = static_cast<swarm::types::ErrorCode>(recorder.last_error_code.load());
    EXPECT_TRUE(code == swarm::types::ErrorCode::EngineOom || code == swarm::types::ErrorCode::EngineCrashed)
        << "Expected EngineOom or EngineCrashed, got " << swarm::types::to_string(code);
}

TEST_F(EngineEmulatorTest, OomExitScenario) {
    using namespace std::chrono_literals;

    const auto wrapper = create_emulator_wrapper(emulator_script_, 18083, "oom_exit");

    swarm::initiator::EventLoop loop{[](const swarm::initiator::Event&) {}};
    swarm::initiator::engine::Engine engine{loop, wrapper};

    swarm::initiator::engine::LaunchConfig config;
    config.model_path = "/test/model.gguf";
    config.host = "127.0.0.1";
    config.port = 18083;

    std::exception_ptr failure;
    bool done = false;
    std::atomic<bool> error_received{false};
    std::atomic<int> last_code{-1};
    bool oom_observed = false;

    auto callbacks = swarm::initiator::dispatcher::GenerationCallbacks{
        .on_started = [](swarm::initiator::dispatcher::EngineStartedInfo) {},
        .on_token = [](const std::string&) {},
        .on_done = [](const swarm::initiator::dispatcher::GenerationDone&) {},
        .on_error =
            [&](const swarm::initiator::dispatcher::GenerationFailure& f) {
                last_code = static_cast<int>(f.code);
                error_received = true;
            },
    };

    boost::asio::co_spawn(
        loop.ioc(),
        [&]() -> boost::asio::awaitable<void> {
            const auto start_result = engine.start(config);
            if (!start_result.has_value()) {
                done = true;
                loop.stop();
                co_return;
            }

            const auto ready = co_await engine.wait_ready(10s);
            if (!ready.has_value()) {
                // OOM at startup: wait_ready returns ProcessKilled.
                if (ready.error() == swarm::initiator::engine::EngineError::ProcessKilled) {
                    oom_observed = true;
                }
                co_await engine.stop();
                done = true;
                loop.stop();
                co_return;
            }

            swarm::initiator::dispatcher::GenerationRequest req;
            req.request_id = swarm::types::RequestId{};
            req.payload = std::make_shared<const nlohmann::json>(nlohmann::json{
                {"messages", nlohmann::json::array({nlohmann::json{{"role", "user"}, {"content", "hello"}}})}});

            auto handle = engine.start_generation(req, callbacks);
            if (!handle) {
                co_await engine.stop();
                done = true;
                loop.stop();
                co_return;
            }

            for (int i = 0; i < 500 && !error_received; ++i) {
                boost::asio::steady_timer t{loop.ioc()};
                t.expires_after(10ms);
                boost::system::error_code ec;
                co_await t.async_wait(boost::asio::redirect_error(boost::asio::use_awaitable, ec));
            }

            if (error_received &&
                static_cast<swarm::types::ErrorCode>(last_code.load()) == swarm::types::ErrorCode::EngineOom) {
                oom_observed = true;
            }

            co_await engine.stop();
            done = true;
            loop.stop();
        },
        [&failure](std::exception_ptr e) { failure = std::move(e); });

    loop.run();

    EXPECT_FALSE(failure);
    EXPECT_TRUE(done);
    EXPECT_TRUE(oom_observed) << "OOM not classified: error_received=" << error_received.load() << ", last_code="
                              << swarm::types::to_string(static_cast<swarm::types::ErrorCode>(last_code.load()));
}

TEST_F(EngineEmulatorTest, CancelScenario) {
    using namespace std::chrono_literals;

    // There is no "cancel" scenario; "normal" already
    // implements cancel — early connection close releases the slot.
    // Default 4 chunks × 0.1 s delay = ~0.4 s stream; we detect first token
    // within 10 ms and call cancel() well before the second chunk arrives.
    const auto wrapper = create_emulator_wrapper(emulator_script_, 18084, "normal");

    swarm::initiator::EventLoop loop{[](const swarm::initiator::Event&) {}};
    swarm::initiator::engine::Engine engine{loop, wrapper};

    swarm::initiator::engine::LaunchConfig config;
    config.model_path = "/test/model.gguf";
    config.host = "127.0.0.1";
    config.port = 18084;

    std::atomic<bool> done_stopped{false};
    std::atomic<bool> done_other{false};
    std::atomic<bool> error_seen{false};
    std::atomic<int> token_count{0};

    auto callbacks = swarm::initiator::dispatcher::GenerationCallbacks{
        .on_started = [](swarm::initiator::dispatcher::EngineStartedInfo) {},
        .on_token = [&](const std::string&) { ++token_count; },
        .on_done =
            [&](const swarm::initiator::dispatcher::GenerationDone& d) {
                if (d.reason == swarm::types::DoneReason::Stopped) {
                    done_stopped = true;
                } else {
                    done_other = true;
                }
            },
        .on_error = [&](const swarm::initiator::dispatcher::GenerationFailure&) { error_seen = true; },
    };

    std::exception_ptr failure;
    bool done = false;

    boost::asio::co_spawn(
        loop.ioc(),
        [&]() -> boost::asio::awaitable<void> {
            const auto start_result = engine.start(config);
            if (!start_result.has_value()) {
                done = true;
                loop.stop();
                co_return;
            }
            const auto ready = co_await engine.wait_ready(10s);
            if (!ready.has_value()) {
                co_await engine.stop();
                done = true;
                loop.stop();
                co_return;
            }

            swarm::initiator::dispatcher::GenerationRequest req;
            req.request_id = swarm::types::RequestId{};
            req.payload = std::make_shared<const nlohmann::json>(nlohmann::json{
                {"messages", nlohmann::json::array({nlohmann::json{{"role", "user"}, {"content", "hello"}}})}});

            auto handle = engine.start_generation(req, callbacks);
            if (!handle) {
                co_await engine.stop();
                done = true;
                loop.stop();
                co_return;
            }

            // Wait until at least one token arrived, then cancel mid-stream.
            for (int i = 0; i < 500 && token_count.load() == 0 && !done_stopped.load(); ++i) {
                boost::asio::steady_timer t{loop.ioc()};
                t.expires_after(10ms);
                boost::system::error_code ec;
                co_await t.async_wait(boost::asio::redirect_error(boost::asio::use_awaitable, ec));
            }

            handle->cancel();

            // Wait for done(Stopped) — engine must emit it after cancel.
            for (int i = 0; i < 500 && !done_stopped.load(); ++i) {
                boost::asio::steady_timer t{loop.ioc()};
                t.expires_after(10ms);
                boost::system::error_code ec;
                co_await t.async_wait(boost::asio::redirect_error(boost::asio::use_awaitable, ec));
            }

            co_await engine.stop();
            done = true;
            loop.stop();
        },
        [&failure](std::exception_ptr e) { failure = std::move(e); });

    loop.run();

    EXPECT_FALSE(failure);
    EXPECT_TRUE(done);
    EXPECT_TRUE(done_stopped.load()) << "Expected done(Stopped) after cancel; token_count=" << token_count.load()
                                     << ", error_seen=" << error_seen.load();
    EXPECT_FALSE(done_other.load()) << "Expected Stopped, got a non-Stopped done";
}

}  // namespace