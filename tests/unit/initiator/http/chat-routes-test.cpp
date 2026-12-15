#include <gtest/gtest.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <nlohmann/json.hpp>
#include <string>
#include <thread>

#include "dispatcher/uuid.hpp"
#include "http/backend.hpp"
#include "http/http_application.hpp"
#include "http/http_server.hpp"
#include "http/stubs.hpp"
#include "http_fakes.hpp"
#include "http_test_client.hpp"
#include "loop/event_loop.hpp"

namespace swarm::initiator::http {
namespace {

using nlohmann::json;
using test::send_request;
using test::beast_http::verb;

constexpr std::string_view kRequestId = "00000000-0000-4000-8000-000000000002";

[[nodiscard]] std::map<std::string, std::string> json_headers() { return {{"Content-Type", "application/json"}}; }

[[nodiscard]] std::string chat_body(std::string_view request_id = kRequestId) {
    return json{
        {"request_id", std::string{request_id}},
        {"messages", json::array({json{{"role", "user"}, {"content", "hello"}}})},
        {"params", json::object()},
        {"extra_field", "kept"},
    }
        .dump();
}

class ChatRoutesTest : public ::testing::Test {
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

    [[nodiscard]] test::Received get(const std::string& target) { return send_request(port(), verb::get, target); }

    [[nodiscard]] test::Received post(const std::string& target, const std::string& body,
                                      const std::map<std::string, std::string>& headers = json_headers()) {
        return send_request(port(), verb::post, target, body, headers);
    }

    HttpDependencies dependencies_;
    std::shared_ptr<test::FakeStateProvider> state_;
    std::shared_ptr<test::FakeContextEstimator> context_;
    std::shared_ptr<test::FakeChatBackend> chat_;
    std::unique_ptr<EventLoop> loop_;
    std::unique_ptr<HttpServer> server_;
    std::thread worker_;
};

TEST_F(ChatRoutesTest, StateReturnsSnapshotJson) {
    StateSnapshot snapshot;
    snapshot.state = "ready";
    snapshot.model_state = "answering";
    snapshot.rebuild_pending = true;
    snapshot.draining = true;
    snapshot.address = "192.168.1.10:1042";
    snapshot.deploy_phase = "verify";
    snapshot.eta_ms = 1500;
    snapshot.progress.push_back(
        ProgressEntry{.node_id = "n1", .name = "node-a", .progress_pct = 42, .memory_current_bytes = 1024});
    NodeStateEntry node;
    node.name = "node-a";
    node.role = "neighbor";
    node.memory_gb = 8.0;
    node.layers = {18, 19, 20};
    node.rtt_ms = 0.42;
    node.work_share_pct = 6.25;
    node.state = "lost";
    snapshot.nodes.push_back(node);
    snapshot.speeds.s1_single_pc = 5.5;
    snapshot.speeds.baseline_mode = "ram_only";
    snapshot.speeds.predicted_tok_s = 3.5;
    snapshot.speeds.actual_tok_s = 3.25;
    snapshot.speeds.last_answer_tok_s = 3.1;
    snapshot.queue.active = 1;
    snapshot.queue.waiting = 4;
    state_->value = snapshot;

    const auto response = get("/api/v1/state");
    ASSERT_EQ(response.status, 200);
    EXPECT_EQ(response.content_type(), "application/json");
    const auto body = json::parse(response.body);
    EXPECT_EQ(body.at("state"), "ready");
    EXPECT_EQ(body.at("model_state"), "answering");
    EXPECT_TRUE(body.at("flags").at("rebuild_pending").get<bool>());
    EXPECT_TRUE(body.at("flags").at("draining").get<bool>());
    EXPECT_EQ(body.at("address"), "192.168.1.10:1042");
    EXPECT_EQ(body.at("deploy_phase"), "verify");
    EXPECT_EQ(body.at("eta_ms"), 1500);
    EXPECT_EQ(body.at("progress").at(0).at("progress_pct"), 42);
    EXPECT_EQ(body.at("nodes").at(0).at("layers"), json::array({18, 19, 20}));
    EXPECT_DOUBLE_EQ(body.at("nodes").at(0).at("rtt_ms").get<double>(), 0.42);
    EXPECT_DOUBLE_EQ(body.at("nodes").at(0).at("work_share_pct").get<double>(), 6.25);
    EXPECT_EQ(body.at("nodes").at(0).at("state"), "lost");
    EXPECT_DOUBLE_EQ(body.at("speeds").at("predicted_tok_s").get<double>(), 3.5);
    EXPECT_EQ(body.at("speeds").at("baseline_mode"), "ram_only");
    EXPECT_EQ(body.at("queue").at("active"), 1);
    EXPECT_EQ(body.at("queue").at("waiting"), 4);
    EXPECT_EQ(state_->calls, 1);
}

TEST_F(ChatRoutesTest, ChatSubmitAcceptedReturns202AndPreservesPayload) {
    const auto response = post("/api/v1/chat", chat_body());
    ASSERT_EQ(response.status, 202);
    const auto body = json::parse(response.body);
    EXPECT_EQ(body.at("request_id"), std::string{kRequestId});
    EXPECT_EQ(body.at("events_url"), "/api/v1/chat/" + std::string{kRequestId} + "/events");
    EXPECT_EQ(body.at("attempt"), 1);
    ASSERT_EQ(chat_->submitted.size(), 1U);
    EXPECT_EQ(chat_->submitted.front().id_text, std::string{kRequestId});
    EXPECT_EQ(chat_->submitted.front().payload.at("extra_field"), "kept");
    EXPECT_EQ(chat_->submitted.front().payload.at("messages").at(0).at("content"), "hello");
}

TEST_F(ChatRoutesTest, ChatSubmitDuplicateReturnsIdempotent202) {
    chat_->submit_status = dispatcher::SubmitStatus::Duplicate;
    chat_->attempt = 2;
    chat_->events_url = "/api/v1/chat/custom/events";
    const auto response = post("/api/v1/chat", chat_body());
    ASSERT_EQ(response.status, 202);
    const auto body = json::parse(response.body);
    EXPECT_EQ(body.at("events_url"), "/api/v1/chat/custom/events");
    EXPECT_EQ(body.at("attempt"), 2);
}

TEST_F(ChatRoutesTest, ChatSubmitRejectsInvalidJsonAndContentType) {
    EXPECT_EQ(post("/api/v1/chat", "{}").status, 400);
    EXPECT_EQ(post("/api/v1/chat", "{").status, 400);
    EXPECT_EQ(post("/api/v1/chat", chat_body("not-a-uuid")).status, 400);

    const auto wrong_type = post("/api/v1/chat", chat_body(), {{"Content-Type", "text/plain"}});
    EXPECT_EQ(wrong_type.status, 415);
    EXPECT_EQ(json::parse(wrong_type.body).at("error").at("code"), "protocol_error");

    const auto empty_messages =
        post("/api/v1/chat", json{{"request_id", std::string{kRequestId}}, {"messages", json::array()}}.dump());
    EXPECT_EQ(empty_messages.status, 400);
    EXPECT_EQ(json::parse(empty_messages.body).at("error").at("code"), "protocol_error");
}

TEST_F(ChatRoutesTest, ChatSubmitMapsDispatcherRejections) {
    struct Case {
        std::string code;
        std::uint16_t http_status;
        dispatcher::SubmitStatus submit_status;
        bool has_retry_after;
    };
    const std::array<Case, 5> cases{{
        {"queue_full", 429, dispatcher::SubmitStatus::QueueFull, true},
        {"page_busy", 409, dispatcher::SubmitStatus::PageBusy, false},
        {"model_not_started", 409, dispatcher::SubmitStatus::ModelNotStarted, false},
        {"disbanded", 409, dispatcher::SubmitStatus::Disbanded, false},
        {"protocol_error", 400, dispatcher::SubmitStatus::ProtocolError, false},
    }};
    for (const auto& test_case : cases) {
        chat_->submit_status = test_case.submit_status;
        const auto response = post("/api/v1/chat", chat_body());
        EXPECT_EQ(response.status, test_case.http_status);
        EXPECT_EQ(json::parse(response.body).at("error").at("code"), test_case.code);
        if (test_case.has_retry_after) {
            EXPECT_EQ(response.header("retry-after"), "1");
        }
    }
}

TEST_F(ChatRoutesTest, ChatSubmitRejectsBodyOverOneMiB) {
    namespace asio = boost::asio;
    namespace beast = boost::beast;
    using tcp = asio::ip::tcp;

    asio::io_context io;
    tcp::socket socket{io};
    socket.connect({asio::ip::make_address("127.0.0.1"), port()});
    const std::string head =
        "POST /api/v1/chat HTTP/1.1\r\n"
        "Host: 127.0.0.1\r\n"
        "Content-Type: application/json\r\n"
        "Content-Length: 1048577\r\n"
        "\r\n";
    asio::write(socket, asio::buffer(head));

    beast::flat_buffer buffer;
    beast::http::response_parser<beast::http::string_body> parser;
    boost::system::error_code ec;
    beast::http::read(socket, buffer, parser, ec);
    ASSERT_FALSE(ec) << ec.message();
    EXPECT_EQ(parser.get().result_int(), 413);
    EXPECT_NE(parser.get().body().find("protocol_error"), std::string::npos);
    socket.close();
}

TEST_F(ChatRoutesTest, ChatCancelMapsStatusesAndValidatesUuid) {
    const auto cancel = [this](std::string_view request_id) {
        return post("/api/v1/chat/" + std::string{request_id} + "/cancel", "{}");
    };

    chat_->cancel_status = dispatcher::CancelStatus::CancelledWaiting;
    auto response = cancel(kRequestId);
    ASSERT_EQ(response.status, 200);
    EXPECT_EQ(json::parse(response.body).at("status"), "cancelled");
    EXPECT_EQ(json::parse(response.body).at("request_id"), std::string{kRequestId});
    EXPECT_EQ(dispatcher::format_uuid(*chat_->last_cancel_id), std::string{kRequestId});

    chat_->cancel_status = dispatcher::CancelStatus::CancelledActive;
    response = cancel(kRequestId);
    ASSERT_EQ(response.status, 200);
    EXPECT_EQ(json::parse(response.body).at("status"), "stopping");

    chat_->cancel_status = dispatcher::CancelStatus::Recovering;
    response = cancel(kRequestId);
    ASSERT_EQ(response.status, 200);
    EXPECT_EQ(json::parse(response.body).at("status"), "stopping");

    chat_->cancel_status = dispatcher::CancelStatus::AlreadyTerminal;
    response = cancel(kRequestId);
    ASSERT_EQ(response.status, 200);
    EXPECT_EQ(json::parse(response.body).at("status"), "already_terminal");

    chat_->cancel_status = dispatcher::CancelStatus::UnknownRequest;
    response = cancel(kRequestId);
    EXPECT_EQ(response.status, 404);
    EXPECT_EQ(json::parse(response.body).at("error").at("code"), "protocol_error");

    response = cancel("not-a-uuid");
    EXPECT_EQ(response.status, 400);
    chat_->cancel_status = dispatcher::CancelStatus::CancelledWaiting;
}

TEST_F(ChatRoutesTest, ContextEstimateReadyUnavailableAndError) {
    const auto body = json{{"messages", json::array({json{{"role", "user"}, {"content", "hola"}}})}}.dump();

    context_->estimate_value = dispatcher::ContextEstimate{.tokens = 1234, .limit = 8192, .pct = 15.06};
    context_->error_code = types::ErrorCode::ProtocolError;
    auto response = post("/api/v1/context/estimate", body);
    ASSERT_EQ(response.status, 200);
    auto parsed = json::parse(response.body);
    EXPECT_EQ(parsed.at("tokens"), 1234);
    EXPECT_EQ(parsed.at("limit"), 8192);
    EXPECT_DOUBLE_EQ(parsed.at("pct").get<double>(), 15.06);
    EXPECT_TRUE(parsed.at("available").get<bool>());
    EXPECT_EQ(context_->last_messages, json::array({json{{"role", "user"}, {"content", "hola"}}}));

    context_->estimate_value.reset();
    context_->error_code = types::ErrorCode::ModelNotStarted;
    response = post("/api/v1/context/estimate", body);
    ASSERT_EQ(response.status, 200);
    parsed = json::parse(response.body);
    EXPECT_EQ(parsed.at("tokens"), 0);
    EXPECT_EQ(parsed.at("limit"), 8192);
    EXPECT_DOUBLE_EQ(parsed.at("pct").get<double>(), 0.0);
    EXPECT_FALSE(parsed.at("available").get<bool>());

    context_->error_code = types::ErrorCode::EngineCrashed;
    response = post("/api/v1/context/estimate", body);
    EXPECT_EQ(response.status, 503);
    EXPECT_EQ(json::parse(response.body).at("error").at("code"), "engine_crashed");

    EXPECT_EQ(post("/api/v1/context/estimate", "{}").status, 400);
    EXPECT_EQ(post("/api/v1/context/estimate", R"({"messages":[1]})").status, 400);
    EXPECT_EQ(post("/api/v1/context/estimate", body, {{"Content-Type", "text/plain"}}).status, 415);
}

TEST_F(ChatRoutesTest, StateRouteRejectsNonGet) {
    const auto response = post("/api/v1/state", "{}");
    EXPECT_EQ(response.status, 405);
    EXPECT_EQ(response.header("allow"), "GET");
}

TEST_F(ChatRoutesTest, HangingBackendReturns503CancelledAfterTimeout) {
    context_->defer_callback = true;
    const auto body = json{{"messages", json::array({json{{"role", "user"}, {"content", "hang"}}})}}.dump();
    const auto started = std::chrono::steady_clock::now();
    const auto response = post("/api/v1/context/estimate", body);
    const auto elapsed = std::chrono::steady_clock::now() - started;
    EXPECT_EQ(response.status, 503);
    EXPECT_EQ(json::parse(response.body).at("error").at("code"), "cancelled");
    EXPECT_GE(elapsed, std::chrono::milliseconds{2500});
    EXPECT_LT(elapsed, std::chrono::seconds{10});
}

}  // namespace

}  // namespace swarm::initiator::http
