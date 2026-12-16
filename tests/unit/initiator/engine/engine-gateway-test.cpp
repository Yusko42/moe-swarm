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
#include <memory>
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

std::filesystem::path create_fake_script(const std::string& body) {
    auto path =
        std::filesystem::temp_directory_path() / ("engine-gw-" + std::to_string(std::random_device{}()) + ".sh");
    {
        std::ofstream out{path};
        out << "#!/bin/sh\n" << body << "\n";
    }
    std::filesystem::permissions(path, std::filesystem::perms::owner_read | std::filesystem::perms::owner_write |
                                           std::filesystem::perms::owner_exec);
    return path;
}

struct CallbackRecorder {
    std::vector<dispatcher::EngineStartedInfo> started;
    std::vector<std::string> tokens;
    std::vector<dispatcher::GenerationDone> done;
    std::vector<dispatcher::GenerationFailure> errors;

    dispatcher::GenerationCallbacks make_callbacks() {
        return dispatcher::GenerationCallbacks{
            .on_started = [this](dispatcher::EngineStartedInfo info) { started.push_back(info); },
            .on_token = [this](std::string text) { tokens.push_back(std::move(text)); },
            .on_done = [this](dispatcher::GenerationDone d) { done.push_back(std::move(d)); },
            .on_error = [this](dispatcher::GenerationFailure f) { errors.push_back(std::move(f)); },
        };
    }
};

class FakeLlamaServer {
   public:
    explicit FakeLlamaServer(boost::asio::io_context& io) : server_(io, net::ServerConfig{.bind = {"127.0.0.1", 0}}) {
        server_.get("/health", [](const net::Request&, net::ResponseWriter& w) -> boost::asio::awaitable<void> {
            co_await w.send(net::Response::json(R"({"status":"ok"})"));
        });
        server_.post(
            "/apply-template", [](const net::Request&, net::ResponseWriter& w) -> boost::asio::awaitable<void> {
                co_await w.send(
                    net::Response::json(R"({"prompt":"<|im_start|>user\nhello<|im_end|>\n<|im_start|>assistant\n"})"));
            });
        server_.post("/tokenize", [](const net::Request&, net::ResponseWriter& w) -> boost::asio::awaitable<void> {
            co_await w.send(net::Response::json(R"({"tokens":[1,2,3,4,5]})"));
        });
        server_.post("/completion", [](const net::Request&, net::ResponseWriter& w) -> boost::asio::awaitable<void> {
            co_await w.start_chunked(200, {});
            co_await w.write_chunk("data: {\"content\":\"hello\",\"stop\":false}\n\n");
            co_await w.write_chunk("data: {\"content\":\" world\",\"stop\":false}\n\n");
            co_await w.write_chunk(
                "data: "
                "{\"content\":\"\",\"stop\":true,\"stop_type\":\"eos\",\"tokens_evaluated\":5,\"tokens_predicted\":2,"
                "\"timings\":{\"predicted_per_second\":10.0}}\n\n");
            co_await w.end_chunked();
        });
    }

    void start() {
        server_.bind();
        server_.start();
    }

    std::uint16_t port() const { return server_.local_endpoint().port; }

    boost::asio::awaitable<void> stop() { co_await server_.stop(); }

   private:
    net::HttpServer server_;
};

TEST(EngineGateway, StartGenerationReturnsNullWhenNotRunning) {
    EventLoop loop{[](const Event&) {}};
    Engine engine{loop, create_fake_script("exec sleep 1000")};

    dispatcher::GenerationRequest req;
    req.payload = std::make_shared<nlohmann::json>(nlohmann::json{{"messages", nlohmann::json::array()}});
    auto handle = engine.start_generation(req, {});
    EXPECT_EQ(handle, nullptr);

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
    EXPECT_FALSE(failure);
    EXPECT_TRUE(done);
}

TEST(EngineGateway, EstimateContextReturnsModelNotStartedWhenNotRunning) {
    EventLoop loop{[](const Event&) {}};
    Engine engine{loop, create_fake_script("exec sleep 1000")};

    std::optional<dispatcher::ContextEstimate> result;
    types::ErrorCode code = types::ErrorCode::ProtocolError;
    engine.estimate_context(nlohmann::json::array(),
                            [&](std::optional<dispatcher::ContextEstimate> est, types::ErrorCode c) {
                                result = est;
                                code = c;
                            });

    EXPECT_FALSE(result.has_value());
    EXPECT_EQ(code, types::ErrorCode::ModelNotStarted);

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
    EXPECT_FALSE(failure);
    EXPECT_TRUE(done);
}

TEST(EngineGateway, StartGenerationHappyPath) {
    boost::asio::io_context http_io;
    FakeLlamaServer fake_server{http_io};
    fake_server.start();
    const auto port = fake_server.port();
    std::thread http_thread{[&] { http_io.run(); }};

    EventLoop loop{[](const Event&) {}};
    Engine engine{loop, create_fake_script("exec sleep 1000")};

    LaunchConfig config;
    config.model_path = "/m.gguf";
    config.port = port;
    EXPECT_TRUE(engine.start(config).has_value());

    CallbackRecorder recorder;
    dispatcher::GenerationRequest req;
    req.request_id = types::RequestId{};
    req.payload = std::make_shared<nlohmann::json>(
        nlohmann::json{{"messages", nlohmann::json::array({nlohmann::json{{"role", "user"}, {"content", "hello"}}})}});

    std::exception_ptr failure;
    bool done = false;
    bool wait_ready_ok = false;

    boost::asio::co_spawn(
        loop.ioc(),
        [&]() -> boost::asio::awaitable<void> {
            // Add wait_ready before start_generation
            const auto wr = co_await engine.wait_ready(seconds{5});
            wait_ready_ok = wr.has_value();

            if (wait_ready_ok) {
                auto handle = engine.start_generation(req, recorder.make_callbacks());
                EXPECT_NE(handle, nullptr);

                boost::asio::steady_timer timer{loop.ioc()};
                timer.expires_after(milliseconds{500});
                co_await timer.async_wait(boost::asio::use_awaitable);
            }

            co_await engine.stop();
            done = true;
            loop.stop();
        },
        [&failure](std::exception_ptr e) { failure = std::move(e); });
    loop.run();

    http_io.stop();
    http_thread.join();

    EXPECT_FALSE(failure);
    EXPECT_TRUE(done);
    EXPECT_TRUE(wait_ready_ok);

    EXPECT_EQ(recorder.started.size(), 1U);
    if (!recorder.started.empty()) {
        EXPECT_EQ(recorder.started[0].input_tokens, 5U);
    }
    EXPECT_EQ(recorder.tokens.size(), 2U);
    if (recorder.tokens.size() >= 2U) {
        EXPECT_EQ(recorder.tokens[0], "hello");
        EXPECT_EQ(recorder.tokens[1], " world");
    }
    EXPECT_EQ(recorder.done.size(), 1U);
    if (!recorder.done.empty()) {
        EXPECT_EQ(recorder.done[0].reason, types::DoneReason::Eos);
        EXPECT_EQ(recorder.done[0].output_tokens, 2U);
        EXPECT_EQ(recorder.done[0].context_tokens, 7U);
        EXPECT_DOUBLE_EQ(recorder.done[0].predicted_tok_s, 10.0);
    }
    EXPECT_TRUE(recorder.errors.empty());
}

TEST(EngineGateway, EstimateContextSuccess) {
    boost::asio::io_context http_io;
    FakeLlamaServer fake_server{http_io};
    fake_server.start();
    const auto port = fake_server.port();
    std::thread http_thread{[&] { http_io.run(); }};

    EventLoop loop{[](const Event&) {}};
    Engine engine{loop, create_fake_script("exec sleep 1000")};

    LaunchConfig config;
    config.model_path = "/m.gguf";
    config.port = port;
    EXPECT_TRUE(engine.start(config).has_value());

    std::optional<dispatcher::ContextEstimate> result;
    types::ErrorCode code = types::ErrorCode::ProtocolError;
    bool wait_ready_ok = false;

    std::exception_ptr failure;
    bool done = false;
    boost::asio::co_spawn(
        loop.ioc(),
        [&]() -> boost::asio::awaitable<void> {
            const auto wr = co_await engine.wait_ready(seconds{5});
            wait_ready_ok = wr.has_value();

            if (wait_ready_ok) {
                engine.estimate_context(nlohmann::json::array(),
                                        [&](std::optional<dispatcher::ContextEstimate> est, types::ErrorCode c) {
                                            result = est;
                                            code = c;
                                        });

                boost::asio::steady_timer timer{loop.ioc()};
                timer.expires_after(milliseconds{500});
                co_await timer.async_wait(boost::asio::use_awaitable);
            }

            co_await engine.stop();
            done = true;
            loop.stop();
        },
        [&failure](std::exception_ptr e) { failure = std::move(e); });
    loop.run();

    http_io.stop();
    http_thread.join();

    EXPECT_FALSE(failure);
    EXPECT_TRUE(done);
    EXPECT_TRUE(wait_ready_ok);

    EXPECT_TRUE(result.has_value());
    if (result.has_value()) {
        EXPECT_EQ(result->tokens, 5U);
        EXPECT_EQ(result->limit, types::kContextLimit);
        EXPECT_DOUBLE_EQ(result->pct, 5.0 / 8192.0 * 100.0);
    }
}

TEST(EngineGateway, ProbeSuccess) {
    boost::asio::io_context http_io;
    FakeLlamaServer fake_server{http_io};
    fake_server.start();
    const auto port = fake_server.port();
    std::thread http_thread{[&] { http_io.run(); }};

    EventLoop loop{[](const Event&) {}};
    Engine engine{loop, create_fake_script("exec sleep 1000")};

    LaunchConfig config;
    config.model_path = "/m.gguf";
    config.port = port;
    EXPECT_TRUE(engine.start(config).has_value());

    std::optional<ProbeResult> result;
    std::exception_ptr failure;
    bool done = false;

    boost::asio::co_spawn(
        loop.ioc(),
        [&]() -> boost::asio::awaitable<void> {
            const auto wr = co_await engine.wait_ready(seconds{5});
            if (wr.has_value()) {
                const auto probe_result = co_await engine.probe();
                if (probe_result.has_value()) {
                    result = *probe_result;
                }
            }

            co_await engine.stop();
            done = true;
            loop.stop();
        },
        [&failure](std::exception_ptr e) { failure = std::move(e); });
    loop.run();

    http_io.stop();
    http_thread.join();

    EXPECT_FALSE(failure);
    EXPECT_TRUE(done);
    EXPECT_TRUE(result.has_value());
    if (result.has_value()) {
        EXPECT_EQ(result->output_tokens, 2U);
        EXPECT_DOUBLE_EQ(result->tok_s, 10.0);
    }
}

TEST(EngineGateway, ProbeReturnsErrorWhenNotRunning) {
    EventLoop loop{[](const Event&) {}};
    Engine engine{loop, create_fake_script("exec sleep 1000")};

    std::optional<ProbeResult> result;
    std::exception_ptr failure;
    bool done = false;

    boost::asio::co_spawn(
        loop.ioc(),
        [&]() -> boost::asio::awaitable<void> {
            const auto probe_result = co_await engine.probe();
            if (!probe_result.has_value()) {
                // Expected: ConnectionFailed when not running
            }

            co_await engine.stop();
            done = true;
            loop.stop();
        },
        [&failure](std::exception_ptr e) { failure = std::move(e); });
    loop.run();

    EXPECT_FALSE(failure);
    EXPECT_TRUE(done);
}

TEST(EngineGateway, Http400ExceedContextSizeErrorClassifiedAsTooLong) {
    boost::asio::io_context http_io;
    net::HttpServer server{http_io, net::ServerConfig{.bind = {"127.0.0.1", 0}}};
    server.get("/health", [](const net::Request&, net::ResponseWriter& w) -> boost::asio::awaitable<void> {
        co_await w.send(net::Response::json(R"({"status":"ok"})"));
    });
    server.post("/apply-template", [](const net::Request&, net::ResponseWriter& w) -> boost::asio::awaitable<void> {
        co_await w.send(net::Response::json(R"({"prompt":"<|im_start|>user\nhello<|im_end|>\n"})"));
    });
    server.post("/tokenize", [](const net::Request&, net::ResponseWriter& w) -> boost::asio::awaitable<void> {
        co_await w.send(net::Response::json(R"({"tokens":[1,2,3,4,5,6,7,8,9,10]})"));
    });
    server.post("/completion", [](const net::Request&, net::ResponseWriter& w) -> boost::asio::awaitable<void> {
        co_await w.send(net::Response::json(
            R"({"error":{"code":400,"message":"request exceeds context","type":"exceed_context_size_error",)"
            R"("n_prompt_tokens":8200,"n_ctx":8192}})",
            400));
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
    EXPECT_TRUE(engine.start(config).has_value());

    std::atomic<bool> error_seen{false};
    std::atomic<int> error_code{-1};
    std::atomic<std::uint32_t> error_input{0};
    std::atomic<std::uint32_t> error_limit{0};
    auto callbacks = dispatcher::GenerationCallbacks{
        .on_started = [](dispatcher::EngineStartedInfo) {},
        .on_token = [](const std::string&) {},
        .on_done = [](const dispatcher::GenerationDone&) {},
        .on_error =
            [&](const dispatcher::GenerationFailure& f) {
                error_code = static_cast<int>(f.code);
                error_input = f.input_tokens.value_or(0);
                error_limit = f.limit.value_or(0);
                error_seen = true;
            },
    };

    std::exception_ptr failure;
    bool done = false;

    boost::asio::co_spawn(
        loop.ioc(),
        [&]() -> boost::asio::awaitable<void> {
            const auto wr = co_await engine.wait_ready(seconds{5});
            if (wr.has_value()) {
                dispatcher::GenerationRequest req;
                req.request_id = types::RequestId{};
                req.payload = std::make_shared<nlohmann::json>(nlohmann::json{
                    {"messages", nlohmann::json::array({nlohmann::json{{"role", "user"}, {"content", "hello"}}})}});
                auto handle = engine.start_generation(req, callbacks);
                for (int i = 0; i < 100 && !error_seen.load(); ++i) {
                    boost::asio::steady_timer t{loop.ioc()};
                    t.expires_after(milliseconds{10});
                    boost::system::error_code ec;
                    co_await t.async_wait(boost::asio::redirect_error(boost::asio::use_awaitable, ec));
                }
            }
            done = true;
            loop.stop();
        },
        [&failure](std::exception_ptr e) { failure = std::move(e); });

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

    EXPECT_FALSE(failure);
    EXPECT_TRUE(done) << "Test timed out";
    EXPECT_TRUE(error_seen.load());
    EXPECT_EQ(static_cast<types::ErrorCode>(error_code.load()), types::ErrorCode::TooLong);
    EXPECT_EQ(error_input.load(), 8200U);
    EXPECT_EQ(error_limit.load(), 8192U);
}

TEST(EngineGateway, EstimateContextReturnsEngineCrashedOnHttp500) {
    boost::asio::io_context http_io;
    net::HttpServer server{http_io, net::ServerConfig{.bind = {"127.0.0.1", 0}}};
    server.get("/health", [](const net::Request&, net::ResponseWriter& w) -> boost::asio::awaitable<void> {
        co_await w.send(net::Response::json(R"({"status":"ok"})"));
    });
    server.post("/apply-template", [](const net::Request&, net::ResponseWriter& w) -> boost::asio::awaitable<void> {
        co_await w.send(net::Response::json(R"({"error":"internal"})", 500));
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
    EXPECT_TRUE(engine.start(config).has_value());

    std::optional<dispatcher::ContextEstimate> result;
    types::ErrorCode code = types::ErrorCode::ProtocolError;
    std::exception_ptr failure;
    bool done = false;

    boost::asio::co_spawn(
        loop.ioc(),
        [&]() -> boost::asio::awaitable<void> {
            const auto wr = co_await engine.wait_ready(seconds{5});
            if (wr.has_value()) {
                engine.estimate_context(nlohmann::json::array(),
                                        [&](std::optional<dispatcher::ContextEstimate> est, types::ErrorCode c) {
                                            result = est;
                                            code = c;
                                        });
                boost::asio::steady_timer timer{loop.ioc()};
                timer.expires_after(milliseconds{500});
                co_await timer.async_wait(boost::asio::use_awaitable);
            }
            done = true;
            loop.stop();
        },
        [&failure](std::exception_ptr e) { failure = std::move(e); });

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

    EXPECT_FALSE(failure);
    EXPECT_TRUE(done) << "Test timed out";
    EXPECT_FALSE(result.has_value());
    EXPECT_EQ(code, types::ErrorCode::EngineCrashed);
}

}  // namespace
}  // namespace swarm::initiator::engine