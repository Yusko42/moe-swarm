#include <gtest/gtest.h>

#include <array>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <chrono>
#include <cstdint>
#include <exception>
#include <map>
#include <memory>
#include <nlohmann/json.hpp>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include "dispatcher/chat_dispatcher.hpp"
#include "dispatcher/uuid.hpp"
#include "http/backend.hpp"
#include "http/dispatcher_backend.hpp"
#include "http/http_application.hpp"
#include "http/http_server.hpp"
#include "http/stubs.hpp"
#include "http_fakes.hpp"
#include "http_test_client.hpp"
#include "loop/event_loop.hpp"

namespace swarm::initiator::http {
namespace {

namespace asio = boost::asio;
namespace beast = boost::beast;
namespace beast_http = beast::http;
using tcp = asio::ip::tcp;
using test::send_request;

constexpr std::string_view kRequestId = "00000000-0000-4000-8000-000000000004";

class NoopHandle final : public dispatcher::GenerationHandle {
   public:
    void cancel() override {}
};

class SseTestEngine final : public dispatcher::EngineGateway {
   public:
    dispatcher::GenerationCallbacks callbacks;
    types::RequestId last_request_id{};
    bool started = false;

    [[nodiscard]] std::unique_ptr<dispatcher::GenerationHandle> start_generation(
        const dispatcher::GenerationRequest& request, dispatcher::GenerationCallbacks generation_callbacks) override {
        started = true;
        last_request_id = request.request_id;
        callbacks = std::move(generation_callbacks);
        return std::make_unique<NoopHandle>();
    }

    void estimate_context(const nlohmann::json& /*messages*/, EstimateCallback callback) override {
        if (callback) {
            callback(std::nullopt, types::ErrorCode::ModelNotStarted);
        }
    }
};

struct RawResponse {
    std::uint16_t status = 0;
    std::map<std::string, std::string> headers;
    std::string body;
    std::string raw;
};

[[nodiscard]] RawResponse parse_raw(const std::string& raw) {
    RawResponse result;
    result.raw = raw;
    const auto header_end = raw.find("\r\n\r\n");
    if (header_end == std::string::npos) {
        return result;
    }
    const auto head = raw.substr(0, header_end);
    result.body = raw.substr(header_end + 4);
    const auto line_end = head.find("\r\n");
    const auto status_line = head.substr(0, line_end);
    const auto first_space = status_line.find(' ');
    if (first_space != std::string::npos) {
        result.status = static_cast<std::uint16_t>(std::stoi(status_line.substr(first_space + 1, 3)));
    }
    std::size_t start = line_end == std::string::npos ? head.size() : line_end + 2;
    while (start < head.size()) {
        const auto end = head.find("\r\n", start);
        const auto line = head.substr(start, end == std::string::npos ? std::string::npos : end - start);
        const auto colon = line.find(':');
        if (colon != std::string::npos) {
            auto name = line.substr(0, colon);
            for (char& ch : name) {
                if (ch >= 'A' && ch <= 'Z') {
                    ch = static_cast<char>(ch - 'A' + 'a');
                }
            }
            auto value = line.substr(colon + 1);
            while (!value.empty() && value.front() == ' ') {
                value.erase(value.begin());
            }
            result.headers.emplace(std::move(name), std::move(value));
        }
        if (end == std::string::npos) {
            break;
        }
        start = end + 2;
    }
    return result;
}

[[nodiscard]] RawResponse read_sse_until_close(std::uint16_t port, const std::string& target) {
    asio::io_context io;
    tcp::socket socket{io};
    socket.connect({asio::ip::make_address("127.0.0.1"), port});

    beast_http::request<beast_http::string_body> request;
    request.method(beast_http::verb::get);
    request.target(target);
    request.version(11);
    request.set(beast_http::field::host, "127.0.0.1");
    request.set(beast_http::field::accept, "text/event-stream");
    request.prepare_payload();
    beast_http::write(socket, request);

    std::string raw;
    std::array<char, 4096> buffer{};
    boost::system::error_code ec;
    while (true) {
        const auto read = socket.read_some(asio::buffer(buffer), ec);
        if (read > 0) {
            raw.append(buffer.data(), read);
        }
        if (ec) {
            break;
        }
    }
    socket.close();
    return parse_raw(raw);
}

[[nodiscard]] RawResponse read_some_and_close(std::uint16_t port, const std::string& target) {
    asio::io_context io;
    tcp::socket socket{io};
    socket.connect({asio::ip::make_address("127.0.0.1"), port});

    beast_http::request<beast_http::string_body> request;
    request.method(beast_http::verb::get);
    request.target(target);
    request.version(11);
    request.set(beast_http::field::host, "127.0.0.1");
    request.set(beast_http::field::accept, "text/event-stream");
    request.prepare_payload();
    beast_http::write(socket, request);

    std::string raw;
    std::array<char, 4096> buffer{};
    boost::system::error_code ec;
    for (int i = 0; i < 20; ++i) {
        const auto read = socket.read_some(asio::buffer(buffer), ec);
        if (read > 0) {
            raw.append(buffer.data(), read);
        }
        if (raw.find("\r\n\r\n") != std::string::npos || ec) {
            break;
        }
    }
    socket.close(ec);
    return parse_raw(raw);
}

class SseRoutesTest : public ::testing::Test {
   protected:
    void SetUp() override {
        dependencies_ = make_default_dependencies();
        state_ = std::make_shared<test::FakeStateProvider>();
        context_ = std::make_shared<test::FakeContextEstimator>();
        chat_ = std::make_shared<test::FakeChatBackend>();
        dependencies_.state = state_;
        dependencies_.context = context_;
        dependencies_.chat = chat_;
        loop_ = std::make_unique<EventLoop>(make_event_dispatcher(dependencies_));
        server_ = std::make_unique<HttpServer>(*loop_, 0);
        ASSERT_TRUE(server_->bind());
        worker_ = std::thread{[this] { loop_->run(); }};
    }

    void TearDown() override {
        loop_->stop();
        if (worker_.joinable()) {
            worker_.join();
        }
    }

    [[nodiscard]] std::uint16_t port() const { return static_cast<std::uint16_t>(server_->port()); }

    HttpDependencies dependencies_;
    std::shared_ptr<test::FakeStateProvider> state_;
    std::shared_ptr<test::FakeContextEstimator> context_;
    std::shared_ptr<test::FakeChatBackend> chat_;
    std::unique_ptr<EventLoop> loop_;
    std::unique_ptr<HttpServer> server_;
    std::thread worker_;
};

TEST_F(SseRoutesTest, PrecheckReturnsHttpErrorsBeforeStreaming) {
    const auto invalid = send_request(port(), beast_http::verb::get, "/api/v1/chat/not-a-uuid/events");
    EXPECT_EQ(invalid.status, 400);
    EXPECT_EQ(nlohmann::json::parse(invalid.body).at("error").at("code"), "protocol_error");

    chat_->precheck_status = dispatcher::AttachStatus::UnknownRequest;
    auto response = send_request(port(), beast_http::verb::get, "/api/v1/chat/" + std::string{kRequestId} + "/events");
    EXPECT_EQ(response.status, 404);
    EXPECT_EQ(nlohmann::json::parse(response.body).at("error").at("code"), "protocol_error");

    chat_->precheck_status = dispatcher::AttachStatus::AlreadyAttached;
    response = send_request(port(), beast_http::verb::get, "/api/v1/chat/" + std::string{kRequestId} + "/events");
    EXPECT_EQ(response.status, 409);
    EXPECT_EQ(nlohmann::json::parse(response.body).at("error").at("code"), "protocol_error");

    chat_->precheck_status = dispatcher::AttachStatus::Finished;
    response = send_request(port(), beast_http::verb::get, "/api/v1/chat/" + std::string{kRequestId} + "/events");
    EXPECT_EQ(response.status, 409);
    EXPECT_EQ(chat_->last_attach_epoch, 0U);
    EXPECT_EQ(chat_->last_sink, nullptr);
}

TEST_F(SseRoutesTest, DeliversEventsAndClosesAfterTerminal) {
    chat_->on_attach = [](const std::shared_ptr<dispatcher::ChatEventSink>& sink) {
        (void)sink->send(
            dispatcher::ChatEvent{.id = 1,
                                  .event = "accepted",
                                  .data = R"({"request_id":"00000000-0000-4000-8000-000000000004","attempt":1})"});
        (void)sink->send(dispatcher::ChatEvent{.id = 2, .event = "token", .data = R"({"text":"hi"})"});
        (void)sink->send(dispatcher::ChatEvent{.id = 3, .event = "done", .data = R"({"reason":"eos"})"});
        sink->close();
    };

    const auto response = read_sse_until_close(port(), "/api/v1/chat/" + std::string{kRequestId} + "/events");
    ASSERT_EQ(response.status, 200);
    EXPECT_EQ(response.headers.at("content-type"), "text/event-stream; charset=utf-8");
    EXPECT_EQ(response.headers.at("cache-control"), "no-cache, no-transform");
    EXPECT_EQ(response.headers.at("x-accel-buffering"), "no");
    EXPECT_NE(response.raw.find("retry: 3000"), std::string::npos);
    EXPECT_NE(response.raw.find("id: 1"), std::string::npos);
    EXPECT_NE(response.raw.find("event: accepted"), std::string::npos);
    EXPECT_NE(response.raw.find("event: token"), std::string::npos);
    EXPECT_NE(response.raw.find(R"({"text":"hi"})"), std::string::npos);
    EXPECT_NE(response.raw.find("event: done"), std::string::npos);
    EXPECT_GE(chat_->last_attach_epoch, 1U);
}

TEST_F(SseRoutesTest, DisconnectNotifiesChatBackend) {
    chat_->on_attach = [](const std::shared_ptr<dispatcher::ChatEventSink>& sink) {
        (void)sink->send(dispatcher::ChatEvent{.id = 1, .event = "token", .data = R"({"text":"x"})"});
    };

    (void)read_some_and_close(port(), "/api/v1/chat/" + std::string{kRequestId} + "/events");
    for (int attempt = 0; attempt < 200 && chat_->disconnect_count.load() == 0; ++attempt) {
        std::this_thread::sleep_for(std::chrono::milliseconds{10});
    }
    EXPECT_GT(chat_->disconnect_count.load(), 0);
    EXPECT_EQ(chat_->last_disconnect_epoch.load(), chat_->last_attach_epoch);
}

TEST_F(SseRoutesTest, AttachFailureClosesStream) {
    chat_->attach_status = dispatcher::AttachStatus::AlreadyAttached;
    const auto response = read_sse_until_close(port(), "/api/v1/chat/" + std::string{kRequestId} + "/events");
    ASSERT_EQ(response.status, 200);
    EXPECT_EQ(response.raw.find("event: token"), std::string::npos);
}

TEST(SseRealDispatcherTest, StreamsAcceptedStartedTokenDoneThroughHttp) {
    SseTestEngine engine;
    dispatcher::ChatDispatcher chat_dispatcher{engine};
    chat_dispatcher.set_model_status(dispatcher::ModelStatus{
        .availability = dispatcher::ModelAvailability::Ready, .deployment_id = 1, .predicted_tok_s = 2.5});
    auto dependencies = make_default_dependencies();
    auto chat_backend = std::make_shared<DispatcherChatBackend>(chat_dispatcher);
    dependencies.chat = chat_backend;
    dependencies.state = std::make_shared<test::FakeStateProvider>();
    dependencies.context = std::make_shared<test::FakeContextEstimator>();
    EventLoop loop{make_event_dispatcher(dependencies)};
    HttpServer server{loop, 0};
    ASSERT_TRUE(server.bind());
    std::thread worker{[&] { loop.run(); }};
    const auto port = static_cast<std::uint16_t>(server.port());

    const auto chat_body =
        nlohmann::json{
            {"request_id", std::string{kRequestId}},
            {"messages", nlohmann::json::array({nlohmann::json{{"role", "user"}, {"content", "hello"}}})},
            {"params", nlohmann::json::object()},
        }
            .dump();
    const auto accepted =
        send_request(port, beast_http::verb::post, "/api/v1/chat", chat_body, {{"Content-Type", "application/json"}});
    ASSERT_EQ(accepted.status, 202);
    ASSERT_TRUE(engine.started);
    const auto events_url = nlohmann::json::parse(accepted.body).at("events_url").get<std::string>();

    std::exception_ptr failure;
    asio::post(loop.ioc(), [&] {
        try {
            engine.callbacks.on_started(dispatcher::EngineStartedInfo{
                .request_id = engine.last_request_id,
                .input_tokens = 5,
                .deployment_id = 1,
                .generation_epoch = 0,
            });
            if (engine.callbacks.on_token) {
                engine.callbacks.on_token("hello");
            }
            engine.callbacks.on_done(dispatcher::GenerationDone{
                .reason = types::DoneReason::Eos,
                .output_tokens = 1,
                .context_tokens = 6,
                .predicted_tok_s = 2.5,
                .timings = std::nullopt,
                .generation_epoch = 0,
            });
        } catch (...) {
            failure = std::current_exception();
        }
    });

    const auto response = read_sse_until_close(port, events_url);
    EXPECT_FALSE(failure != nullptr);
    ASSERT_EQ(response.status, 200);
    EXPECT_NE(response.raw.find("event: accepted"), std::string::npos);
    EXPECT_NE(response.raw.find("event: started"), std::string::npos);
    EXPECT_NE(response.raw.find("event: token"), std::string::npos);
    EXPECT_NE(response.raw.find(R"({"text":"hello"})"), std::string::npos);
    EXPECT_NE(response.raw.find("event: done"), std::string::npos);

    const auto second = send_request(port, beast_http::verb::get, events_url);
    EXPECT_EQ(second.status, 409);
    EXPECT_EQ(chat_backend->check_attach(*dispatcher::parse_uuid(kRequestId)), dispatcher::AttachStatus::Finished);

    loop.stop();
    worker.join();
}

TEST_F(SseRoutesTest, ServerShutdownWithActiveStreamClosesConnection) {
    chat_->on_attach = [](const std::shared_ptr<dispatcher::ChatEventSink>& sink) {
        (void)sink->send(dispatcher::ChatEvent{.id = 1, .event = "token", .data = R"({"text":"x"})"});
    };

    asio::io_context io;
    tcp::socket socket{io};
    socket.connect({asio::ip::make_address("127.0.0.1"), port()});
    beast_http::request<beast_http::string_body> request;
    request.method(beast_http::verb::get);
    request.target("/api/v1/chat/" + std::string{kRequestId} + "/events");
    request.version(11);
    request.set(beast_http::field::host, "127.0.0.1");
    request.prepare_payload();
    beast_http::write(socket, request);

    std::string raw;
    std::array<char, 4096> buffer{};
    boost::system::error_code ec;
    for (int i = 0; i < 20 && raw.find("event: token") == std::string::npos && !ec; ++i) {
        const auto read = socket.read_some(asio::buffer(buffer), ec);
        if (read > 0) {
            raw.append(buffer.data(), read);
        }
    }
    ASSERT_NE(raw.find("event: token"), std::string::npos);

    loop_->stop();
    if (worker_.joinable()) {
        worker_.join();
    }
    server_.reset();

    socket.non_blocking(true, ec);
    bool closed = false;
    for (int i = 0; i < 200 && !closed; ++i) {
        std::array<char, 256> chunk{};
        boost::system::error_code read_ec;
        const auto read = socket.read_some(asio::buffer(chunk), read_ec);
        if (read_ec == asio::error::eof || read_ec == asio::error::connection_reset ||
            read_ec == asio::error::broken_pipe || read_ec == asio::error::not_connected) {
            closed = true;
            break;
        }
        if (read_ec && read_ec != asio::error::would_block && read_ec != asio::error::try_again) {
            closed = true;
            break;
        }
        if (read > 0) {
            continue;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{10});
    }
    EXPECT_TRUE(closed);
    socket.close(ec);
}

}  // namespace

}  // namespace swarm::initiator::http
