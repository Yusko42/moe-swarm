#include "agent/agent.hpp"

#include <gtest/gtest.h>
#include <poll.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <boost/asio/awaitable.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/redirect_error.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <nlohmann/json.hpp>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "agent/protocol.hpp"
#include "auth/session.hpp"
#include "auth/sha256.hpp"
#include "net/http_server.hpp"
#include "net/http_types.hpp"

namespace swarm::agent {
namespace {
namespace asio = boost::asio;
using namespace std::chrono_literals;
using Json = nlohmann::json;

struct PendingMeasure {
    bool started = false;
    bool cancelled = false;
    bool finished = false;
};

Json desired(std::string action, std::uint64_t id = 1) {
    return {{"action", std::move(action)}, {"deployment_id", id}, {"mem_limit_bytes", 1073741824},
            {"rpc_mem_mib", 64},           {"threads", 1},        {"deadline_ms", 15000}};
}

Json join_reply(Json assignment) {
    return {{"swarm_id", "00000000-0000-4000-8000-000000000001"},
            {"node_id", "00000000-0000-4000-8000-000000000002"},
            {"token", "test-token"},
            {"heartbeat_ms", 1000},
            {"loss_timeout_ms", 3000},
            {"desired", std::move(assignment)}};
}

TEST(AgentProtocol, ParsesDesiredAndRejectsNegativeRpcMemory) {
    auto body = join_reply(desired("rpc_running"));
    const auto reply = detail::parse_reply(body, true);
    EXPECT_EQ(reply.desired.action, types::Action::RpcRunning);
    EXPECT_EQ(reply.desired.rpc_mem_mib, 64U);
    EXPECT_EQ(reply.desired.threads, 1U);
    body["desired"]["rpc_mem_mib"] = -1;
    EXPECT_THROW(static_cast<void>(detail::parse_reply(body, true)), std::invalid_argument);
}

TEST(AgentProtocol, RejectsInvalidHeartbeatPeriodAndMissingToken) {
    auto body = join_reply(desired("measure"));
    body["heartbeat_ms"] = 500;
    EXPECT_THROW(static_cast<void>(detail::parse_reply(body, true)), std::invalid_argument);
    body["heartbeat_ms"] = 1000;
    body.erase("token");
    EXPECT_THROW(static_cast<void>(detail::parse_reply(body, true)), Json::exception);
}

class AgentTest : public ::testing::Test {
   protected:
    void SetUp() override {
        auto pattern = (std::filesystem::temp_directory_path() / "swarm-agent-XXXXXX").string();
        ASSERT_NE(::mkdtemp(pattern.data()), nullptr);
        directory_ = pattern;
        write("cgroup.type", "domain\n");
        write("memory.max", "1073741824\n");
        write("memory.swap.max", "0\n");
        write("memory.oom.group", "0\n");
        write("memory.current", "1048576\n");
        write("memory.peak", "2097152\n");
        write("memory.events", "oom 0\noom_kill 0\n");
        write("memory.stat", "anon 1\nfile 2\nslab 3\nsock 4\n");
        write("memory.pressure", "some avg10=0 avg60=0 avg300=0 total=0\nfull avg10=0 avg60=0 avg300=0 total=0\n");
        write("cpu.stat", "usage_usec 10\nuser_usec 7\nsystem_usec 3\n");
        write("pids.max", "max\n");
        write("libggml-cpu-test.so", "test CPU backend\n");
        backend_hashes_.emplace("libggml-cpu-test.so",
                                auth::sha256_hex(auth::sha256_file(directory_ / "libggml-cpu-test.so")));
        ASSERT_EQ(::setenv("SWARM_AGENT_TEST_LOG", (directory_ / "rpc.log").c_str(), 1), 0);
        types::SwarmId swarm{};
        swarm[6] = 0x40;
        swarm[8] = 0x80;
        swarm[15] = 1;
        auto node = swarm;
        node[15] = 2;
        auth_store_ = std::make_unique<auth::AuthSessionStore>(swarm);
        credentials_ = auth_store_->issue(node);
        server_ = std::make_unique<net::HttpServer>(io_, net::ServerConfig{.bind = {"127.0.0.1", 0}});
        server_->post("/agent/v1/join",
                      [this](const net::Request& request, net::ResponseWriter& writer) -> asio::awaitable<void> {
                          ++join_requests_;
                          if (registration_status_ != 200) {
                              co_await writer.send(net::Response::json(registration_body_, registration_status_));
                              co_return;
                          }
                          EXPECT_EQ(request.header("Content-Type"), "application/json");
                          EXPECT_EQ(request.header("X-Protocol-Version"), "1");
                          const auto body = Json::parse(request.body);
                          EXPECT_EQ(body.at("protocol_version"), 1);
                          EXPECT_EQ(body.at("hostname"), "neighbor-test");
                          EXPECT_EQ(body.at("listen").at("rpc_port"), rpc_port_);
                          EXPECT_EQ(body.at("engine").at("binary_sha256"),
                                    auth::sha256_hex(auth::sha256_file(RPC_FIXTURE_PATH)));
                          auto reply = join_reply(assignment_);
                          reply["token"] = credentials_.token;
                          if (join_delay_ > 0ms) {
                              asio::steady_timer delay(io_, join_delay_);
                              co_await delay.async_wait(asio::use_awaitable);
                          }
                          co_await writer.send(net::Response::json(reply.dump()));
                      });
        server_->post(
            "/agent/v1/heartbeat",
            [this](const net::Request& request, net::ResponseWriter& writer) -> asio::awaitable<void> {
                if (!authorized(request)) {
                    co_await writer.send(net::Response::empty(401));
                    co_return;
                }
                EXPECT_EQ(request.header("X-Protocol-Version"), "1");
                const auto body = Json::parse(request.body);
                const auto seq = body.at("seq").get<std::uint64_t>();
                EXPECT_GT(seq, last_seq_);
                last_seq_ = seq;
                pulses_.push_back(std::chrono::steady_clock::now());
                if (heartbeat_hook_) heartbeat_hook_(body);
                if (fail_pulses_) {
                    co_await writer.send(net::Response::empty(503));
                    co_return;
                }
                if (disband_on_running_ && body.at("rpc").at("state") == "running") {
                    assignment_ = desired("disband");
                    disband_requested_ = std::chrono::steady_clock::now();
                }
                if (disband_on_running_ && body.at("rpc").at("state") == "stopped") final_snapshot_seen_ = true;
                if (change_version_ && pulses_.size() == 2) assignment_ = desired("noop");
                if (change_version_ && pulses_.size() == 3) {
                    EXPECT_EQ(body.at("rpc").at("state"), "running");
                }
                if (!heartbeat_hook_ && !change_version_ && !fail_pulses_ && !disband_on_running_ && !leave_received_) {
                    if (pulses_.size() == 2) assignment_ = desired("noop");
                    if (pulses_.size() == 3) assignment_ = desired("measure");
                }
                if (change_version_ && pulses_.size() >= 3 && !leave_received_) assignment_ = desired("rpc_running", 2);
                auto reply = Json{{"server_ts_mono_ns", 1},
                                  {"node_state", reply_state_},
                                  {"desired", leave_received_ && allow_leave_ ? desired("leave_allowed") : assignment_},
                                  {"next_heartbeat_ms", 1000},
                                  {"loss_timeout_ms", 3000}};
                if (response_delay_ > 0ms && body.at("rpc").at("state") != "stopped") {
                    asio::steady_timer delay(io_, response_delay_);
                    co_await delay.async_wait(asio::use_awaitable);
                }
                last_success_ = std::chrono::steady_clock::now();
                co_await writer.send(net::Response::json(reply.dump()));
            });
        server_->post("/agent/v1/leave",
                      [this](const net::Request& request, net::ResponseWriter& writer) -> asio::awaitable<void> {
                          if (!authorized(request)) {
                              co_await writer.send(net::Response::empty(401));
                              co_return;
                          }
                          ++leave_requests_;
                          leave_received_ = true;
                          if (leave_delay_ > 0ms) {
                              asio::steady_timer delay(io_, leave_delay_);
                              co_await delay.async_wait(asio::use_awaitable);
                          }
                          leave_reply_ready_ = true;
                          co_await writer.send(net::Response::json(R"({"requested":true})", 202));
                      });
        server_->bind();
        server_->start();
        asio::ip::tcp::acceptor reserve(io_, {asio::ip::tcp::v4(), 0});
        rpc_port_ = reserve.local_endpoint().port();
    }

    void TearDown() override {
        heartbeat_hook_ = {};
        observed_hook_ = {};
        growing_ = false;
        growth_timer_.cancel();
        check_timer_.cancel();
        agent_.reset();
        server_.reset();
        io_.restart();
        io_.poll();
        if (watched_rpc_ >= 0) ::close(watched_rpc_);
        ::unsetenv("SWARM_AGENT_TEST_LOG");
        std::error_code error;
        std::filesystem::remove_all(directory_, error);
        EXPECT_FALSE(error);
    }

    void write(const std::filesystem::path& name, std::string_view value) const {
        std::ofstream output(directory_ / name);
        output.exceptions(std::ios::badbit | std::ios::failbit);
        output << value;
    }

    bool authorized(const net::Request& request) const {
        const auto header = request.header("Authorization");
        EXPECT_EQ(header, "Bearer " + credentials_.token);
        if (!header.starts_with("Bearer ")) return false;
        const auto token = header.substr(7);
        const auto session = auth_store_->bind(credentials_.session.node_id, token);
        return session && auth_store_->validate(*session, token);
    }

    void launch(const std::optional<net::Endpoint>& initiator = std::nullopt) {
        AgentConfig config;
        config.initiator = initiator.value_or(server_->local_endpoint());
        config.rpc_listen = {"127.0.0.1", rpc_port_};
        config.rpc_executable = RPC_FIXTURE_PATH;
        config.rpc_output = directory_ / "rpc-output.log";
        config.log_file = directory_ / "agent.jsonl";
        config.rpc_launcher = RPC_LAUNCHER_PATH;
        config.cpu_backend_directory = directory_;
        config.cpu_backend_sha256 = backend_hashes_;
        config.cgroup_directory = directory_;
        config.registration = {
            .node_hw_id = std::string(64, 'a'),
            .hostname = "neighbor-test",
            .engine_commit = "test-commit",
            .binary_sha256 = binary_hash_override_.value_or(auth::sha256_hex(auth::sha256_file(RPC_FIXTURE_PATH))),
            .ggml_rpc_version = 3,
            .ram_bytes = types::kGib,
            .mem_available_bytes = 2 * types::kGib,
            .cores = registration_cores_,
            .flags = {},
            .mem_bw_Bps = 1000000000};
        AgentCallbacks callbacks;
        callbacks.measure =
            measure_callback_ ? measure_callback_ : [this](std::stop_token token) -> asio::awaitable<Measurements> {
            EXPECT_FALSE(token.stop_requested());
            ++measures_;
            co_return Measurements{.cpu_score = 1.0,
                                   .bandwidth_Bps = 0,
                                   .progress_pct = std::nullopt,
                                   .available_bytes = 123456,
                                   .mem_bw_Bps = 987654321};
        };
        callbacks.on_observed = [this](const Observed& observed) {
            if (observed_hook_) observed_hook_(observed);
            if (change_version_ && observed.rpc_state == types::RpcState::Running && observed.deployment_id == 2) {
                agent_->stop();
            }
        };
        callbacks.on_exit = [this](ExitReason reason) {
            reason_ = reason;
            io_.stop();
        };
        agent_ = std::make_unique<Agent>(io_, std::move(config), std::move(callbacks));
        agent_->start();
    }

    void run(std::chrono::seconds limit = 8s) {
        io_.run_for(limit);
        ASSERT_TRUE(reason_.has_value());
    }

    void check_terminal_assignment(std::string action, ExitReason expected_reason) {
        assignment_ = desired("rpc_running", 1);
        heartbeat_hook_ = [this, action = std::move(action)](const Json& body) {
            const auto& rpc = body.at("rpc");
            if (rpc.at("state") == "running" && !injected_) {
                injected_ = true;
                assignment_ = desired(action, 2);
            }
            if (rpc.at("state") == "stopped" && injected_) {
                final_snapshot_seen_ = true;
                EXPECT_EQ(rpc.at("deployment_id"), 2);
            }
        };
        launch();
        run();
        EXPECT_TRUE(injected_);
        EXPECT_TRUE(final_snapshot_seen_);
        EXPECT_EQ(reason_, expected_reason);
        EXPECT_EQ(agent_->observed().deployment_id, 2U);
        EXPECT_EQ(agent_->observed().rpc_state, types::RpcState::Stopped);
    }

    [[nodiscard]] std::size_t rpc_starts() const {
        std::ifstream input(directory_ / "rpc.log");
        std::size_t count = 0;
        std::string line;
        while (std::getline(input, line)) ++count;
        return count;
    }

    [[nodiscard]] std::optional<pid_t> rpc_pid() const {
        std::ifstream input(directory_ / "rpc.log");
        pid_t pid = 0;
        if (input >> pid && pid > 0) return pid;
        return std::nullopt;
    }

    void grow_memory() {
        growth_timer_.expires_after(200ms);
        growth_timer_.async_wait([this](auto error) {
            if (error || !growing_) return;
            memory_bytes_ += std::uint64_t{1024} * 1024;
            write("memory.current", std::to_string(memory_bytes_) + "\n");
            grow_memory();
        });
    }

    asio::awaitable<Measurements> pending_measure(std::shared_ptr<PendingMeasure> state, std::stop_token token) {
        state->started = true;
        ++measures_;
        asio::steady_timer wait(io_, 1h);
        std::stop_callback cancel(token, [&wait, state] {
            state->cancelled = true;
            wait.cancel();
        });
        boost::system::error_code error;
        co_await wait.async_wait(asio::redirect_error(asio::use_awaitable, error));
        state->finished = true;
        co_return Measurements{.cpu_score = 999.0, .bandwidth_Bps = 0, .progress_pct = std::nullopt};
    }

    asio::io_context io_;
    asio::steady_timer growth_timer_{io_};
    asio::steady_timer check_timer_{io_};
    std::function<void(const Json&)> heartbeat_hook_;
    std::function<void(const Observed&)> observed_hook_;
    std::function<asio::awaitable<Measurements>(std::stop_token)> measure_callback_;
    std::chrono::milliseconds response_delay_{0};
    std::chrono::milliseconds join_delay_{0};
    std::chrono::milliseconds leave_delay_{0};
    std::string reply_state_ = "assigned";
    std::chrono::steady_clock::time_point last_success_{};
    bool growing_ = false;
    bool injected_ = false;
    int watched_rpc_ = -1;
    std::uint64_t memory_bytes_ = 1048576;

    std::unique_ptr<net::HttpServer> server_;
    std::unique_ptr<Agent> agent_;
    std::filesystem::path directory_;
    Json assignment_ = desired("measure");
    std::vector<std::chrono::steady_clock::time_point> pulses_;
    std::optional<ExitReason> reason_;
    std::uint32_t registration_cores_ = 1;
    std::uint16_t rpc_port_ = 0;
    std::uint64_t last_seq_ = 0;
    unsigned int measures_ = 0;
    bool fail_pulses_ = false;
    bool change_version_ = false;
    bool leave_received_ = false;
    bool leave_reply_ready_ = false;
    unsigned int leave_requests_ = 0;
    bool allow_leave_ = true;
    std::unique_ptr<auth::AuthSessionStore> auth_store_;
    auth::AuthCredentials credentials_{};
    std::optional<std::string> binary_hash_override_;
    std::map<std::string, std::string> backend_hashes_;
    unsigned int join_requests_ = 0;
    unsigned int registration_status_ = 200;
    std::string registration_body_;
    bool disband_on_running_ = false;
    bool final_snapshot_seen_ = false;
    std::optional<std::chrono::steady_clock::time_point> disband_requested_;
};

TEST_F(AgentTest, MeasureReturnsFreshMemoryAndCpuOncePerDeployment) {
    heartbeat_hook_ = [this](const Json& body) {
        if (pulses_.size() == 2 || pulses_.size() == 3) {
            EXPECT_EQ(body.at("measurements").at("cpu_score"), 1.0);
            EXPECT_EQ(body.at("memory").at("available_bytes"), 123456);
            EXPECT_EQ(body.at("measurements").at("mem_bw_Bps"), 987654321);
            EXPECT_EQ(body.at("measurements").at("bandwidth_Bps"), 0);
            EXPECT_EQ(measures_, 1U);
            if (pulses_.size() == 3) assignment_ = desired("measure", 2);
        }
        if (pulses_.size() >= 4) {
            EXPECT_EQ(body.at("rpc").at("deployment_id"), 2);
            EXPECT_EQ(body.at("measurements").at("cpu_score"), 1.0);
            EXPECT_EQ(measures_, 2U);
            agent_->stop();
        }
    };
    launch();
    run();
    EXPECT_GE(pulses_.size(), 4U);
}

TEST_F(AgentTest, FailedMeasureEndsInIdleWithError) {
    measure_callback_ = [](std::stop_token) -> asio::awaitable<Measurements> {
        throw std::runtime_error("benchmark failed");
        co_return Measurements{};
    };
    heartbeat_hook_ = [this](const Json& body) {
        if (body.at("last_error").is_null()) return;
        EXPECT_EQ(agent_->observed().node_state, types::NodeState::Idle);
        EXPECT_EQ(agent_->observed().last_error, types::ErrorCode::NodeIncompatible);
        agent_->stop();
    };
    launch();
    run();
}

TEST_F(AgentTest, InvalidMeasureEndsInIdleWithoutPublishingPartialResult) {
    measure_callback_ = [](std::stop_token) -> asio::awaitable<Measurements> {
        Measurements value;
        value.cpu_score = 1;
        value.available_bytes = 1234;
        co_return value;
    };
    heartbeat_hook_ = [this](const Json& body) {
        if (body.at("last_error").is_null()) return;
        EXPECT_EQ(agent_->observed().node_state, types::NodeState::Idle);
        EXPECT_EQ(agent_->observed().last_error, types::ErrorCode::ProtocolError);
        EXPECT_FALSE(body.at("memory").contains("available_bytes"));
        agent_->stop();
    };
    launch();
    run();
}

TEST_F(AgentTest, RepeatedMeasureIsIdempotentAndHeartbeatsContinue) {
    launch();
    asio::steady_timer stop(io_, 2250ms);
    stop.async_wait([this](auto error) {
        if (!error) agent_->stop();
    });
    run();
    EXPECT_EQ(reason_, ExitReason::Stopped);
    EXPECT_EQ(measures_, 1U);
    ASSERT_GE(pulses_.size(), 3U);
    EXPECT_GE(pulses_.at(1) - pulses_.at(0), 900ms);
    EXPECT_GE(pulses_.at(2) - pulses_.at(1), 900ms);
}

TEST_F(AgentTest, ChangedDeploymentKillsOldRpcBeforeStartingNewOne) {
    assignment_ = desired("rpc_running");
    change_version_ = true;
    launch();
    run();
    EXPECT_EQ(rpc_starts(), 2U);
    EXPECT_EQ(reason_, ExitReason::Stopped);
    EXPECT_EQ(agent_->observed().rpc_state, types::RpcState::Stopped);
}

TEST_F(AgentTest, LostInitiatorStopsRpcAndExits) {
    assignment_ = desired("rpc_running");
    fail_pulses_ = true;
    observed_hook_ = [this](const Observed& observed) {
        if (observed.rpc_state == types::RpcState::Running && watched_rpc_ < 0) {
            const auto pid = rpc_pid();
            if (!pid.has_value()) {
                FAIL() << "Нет pid RPC";
            }
            watched_rpc_ = static_cast<int>(::syscall(SYS_pidfd_open, *pid, 0));
            ASSERT_GE(watched_rpc_, 0);
        }
    };
    launch();
    run();
    ASSERT_GE(watched_rpc_, 0);
    pollfd ready{watched_rpc_, POLLIN, 0};
    EXPECT_EQ(::poll(&ready, 1, 0), 1);
    const auto pid = rpc_pid();
    if (!pid.has_value()) {
        FAIL() << "Нет pid RPC";
    }
    int status = 0;
    errno = 0;
    EXPECT_EQ(::waitpid(*pid, &status, WNOHANG), -1);
    EXPECT_EQ(errno, ECHILD) << "Агент должен собрать свой дочерний процесс до on_exit";
    EXPECT_EQ(reason_, ExitReason::InitiatorLost);
    EXPECT_EQ(agent_->observed().rpc_state, types::RpcState::Stopped);
    EXPECT_EQ(rpc_starts(), 1U);
}

TEST_F(AgentTest, DisbandEscalatesToKillAndReportsStoppedRpc) {
    assignment_ = desired("rpc_running");
    disband_on_running_ = true;
    launch();
    run();
    EXPECT_EQ(reason_, ExitReason::Disbanded);
    EXPECT_TRUE(final_snapshot_seen_);
    ASSERT_TRUE(disband_requested_.has_value());
    EXPECT_GE(std::chrono::steady_clock::now() - *disband_requested_, 1900ms);
    EXPECT_EQ(rpc_starts(), 1U);
}

TEST_F(AgentTest, LeaveWaitsForPermissionFromInitiator) {
    launch();
    asio::steady_timer leave(io_, 100ms);
    leave.async_wait([this](auto error) {
        if (!error) agent_->request_leave();
    });
    run();
    EXPECT_TRUE(leave_received_);
    EXPECT_EQ(leave_requests_, 1U);
    EXPECT_EQ(reason_, ExitReason::Left);
}

TEST_F(AgentTest, ConsecutiveLeaveCommandsNotifyOnceBeforeFinalHeartbeat) {
    assignment_ = desired("rpc_running");
    allow_leave_ = false;
    heartbeat_hook_ = [this](const Json& body) {
        if (body.at("rpc").at("state") == "running" && !injected_) {
            injected_ = true;
            agent_->request_leave();
            agent_->request_leave(true);
        } else if (injected_ && body.at("rpc").at("state") == "stopped") {
            EXPECT_EQ(leave_requests_, 1U);
            final_snapshot_seen_ = true;
        }
    };
    launch();
    run(3s);
    EXPECT_TRUE(final_snapshot_seen_);
    EXPECT_EQ(leave_requests_, 1U);
    EXPECT_EQ(reason_, ExitReason::Left);
}

TEST_F(AgentTest, ConsecutiveLeavesDuringJoinWaitForTokenAndSkipRpcStart) {
    assignment_ = desired("rpc_running");
    launch();
    agent_->request_leave();
    agent_->request_leave(true);
    run(2s);
    EXPECT_EQ(join_requests_, 1U);
    EXPECT_EQ(leave_requests_, 1U);
    EXPECT_EQ(rpc_starts(), 0U);
    EXPECT_EQ(reason_, ExitReason::Left);
}

TEST_F(AgentTest, ForcedLeaveWaitsForDelayedJoinBeforeStartingLeaveTimeout) {
    assignment_ = desired("rpc_running");
    join_delay_ = 800ms;
    leave_delay_ = 200ms;
    heartbeat_hook_ = [this](const Json& body) {
        EXPECT_TRUE(leave_reply_ready_);
        EXPECT_EQ(body.at("rpc").at("state"), "stopped");
    };
    launch();
    agent_->request_leave();
    agent_->request_leave(true);
    run(3s);
    EXPECT_EQ(join_requests_, 1U);
    EXPECT_EQ(leave_requests_, 1U);
    EXPECT_EQ(pulses_.size(), 1U);
    EXPECT_EQ(rpc_starts(), 0U);
    EXPECT_EQ(reason_, ExitReason::Left);
}

TEST_F(AgentTest, ForcedLeaveDuringJoinTimeoutReportsRegistrationFailure) {
    join_delay_ = 5s;
    launch();
    agent_->request_leave();
    agent_->request_leave(true);
    run(4s);
    EXPECT_EQ(join_requests_, 1U);
    EXPECT_EQ(leave_requests_, 0U);
    EXPECT_TRUE(pulses_.empty());
    EXPECT_EQ(rpc_starts(), 0U);
    EXPECT_EQ(reason_, ExitReason::RegistrationFailed);
}

TEST_F(AgentTest, ForcedLeaveBoundsWaitForUnresponsiveInitiator) {
    leave_delay_ = 5s;
    heartbeat_hook_ = [this](const Json&) {
        if (injected_) return;
        injected_ = true;
        agent_->request_leave();
        agent_->request_leave(true);
    };
    launch();
    run(2s);
    EXPECT_EQ(leave_requests_, 1U);
    EXPECT_EQ(reason_, ExitReason::Left);
}

TEST_F(AgentTest, HeartbeatPeriodStaysWithinBoundsWithSlowResponses) {
    response_delay_ = 1500ms;
    heartbeat_hook_ = [](const Json&) {};
    launch();
    check_timer_.expires_after(3500ms);
    check_timer_.async_wait([this](auto error) {
        if (!error) agent_->stop();
    });
    run();
    ASSERT_GE(pulses_.size(), 2U);
    EXPECT_GE(pulses_.at(1) - pulses_.at(0), 900ms);
    EXPECT_LE(pulses_.at(1) - pulses_.at(0), 1100ms);
}

TEST_F(AgentTest, GrowingLoadUsesFifteenSecondLossTimeoutBeforeAssignedState) {
    assignment_ = desired("rpc_running");
    reply_state_ = "idle";
    heartbeat_hook_ = [this](const Json&) {
        if (pulses_.size() >= 3) fail_pulses_ = true;
    };
    observed_hook_ = [this](const Observed& observed) {
        if (observed.rpc_state == types::RpcState::Running && !growing_) {
            growing_ = true;
            agent_->update_measurements({.cpu_score = 1.0, .bandwidth_Bps = 0, .progress_pct = 10});
            grow_memory();
        }
    };
    launch();
    run(19s);
    EXPECT_EQ(reason_, ExitReason::InitiatorLost);
    EXPECT_GE(std::chrono::steady_clock::now() - last_success_, 14s);
    EXPECT_LE(std::chrono::steady_clock::now() - last_success_, 16500ms);
    EXPECT_EQ(agent_->observed().rpc_state, types::RpcState::Stopped);
}

TEST_F(AgentTest, OomErrorSurvivesProcessExitInSameMonitorTick) {
    assignment_ = desired("rpc_running");
    heartbeat_hook_ = [](const Json&) {};
    observed_hook_ = [this](const Observed& observed) {
        if (observed.rpc_state == types::RpcState::Running && !injected_) {
            injected_ = true;
            const auto pid = rpc_pid();
            if (!pid.has_value()) {
                FAIL() << "Нет pid тестового RPC";
            }
            watched_rpc_ = static_cast<int>(::syscall(SYS_pidfd_open, *pid, 0));
            ASSERT_GE(watched_rpc_, 0);
            write("memory.events", "oom 1\noom_kill 1\n");
            ASSERT_EQ(::kill(*pid, SIGKILL), 0);
            pollfd ready{watched_rpc_, POLLIN, 0};
            ASSERT_EQ(::poll(&ready, 1, 1000), 1);
            // Смерть RPC и новый счётчик OOM доступны до следующего чтения cgroup.
            std::this_thread::sleep_for(300ms);
        } else if (injected_ && observed.rpc_state == types::RpcState::Failed) {
            agent_->stop();
        }
    };
    launch();
    run();
    EXPECT_TRUE(injected_);
    EXPECT_EQ(agent_->observed().last_error, types::ErrorCode::EngineOom);
}

TEST_F(AgentTest, ForeignDeploymentFencesRpcEvenWithMalformedParameters) {
    assignment_ = desired("rpc_running");
    heartbeat_hook_ = [this](const Json& body) {
        if (body.at("rpc").at("state") != "running" || injected_) return;
        injected_ = true;
        const auto pid = rpc_pid();
        if (!pid.has_value()) {
            FAIL() << "Нет pid тестового RPC";
        }
        watched_rpc_ = static_cast<int>(::syscall(SYS_pidfd_open, *pid, 0));
        ASSERT_GE(watched_rpc_, 0);
        assignment_ = desired("rpc_running", 2);
        assignment_.erase("threads");
        check_timer_.expires_after(300ms);
        check_timer_.async_wait([this](auto error) {
            if (error) return;
            pollfd ready{watched_rpc_, POLLIN, 0};
            EXPECT_EQ(::poll(&ready, 1, 0), 1) << "Старый RPC продолжает работать после чужого deployment_id";
            agent_->stop();
        });
    };
    launch();
    run();
    EXPECT_TRUE(injected_);
    EXPECT_EQ(rpc_starts(), 1U);
}

TEST_F(AgentTest, RejectsRpcBudgetAboveNodeLimitBeforeLaunch) {
    assignment_ = desired("rpc_running");
    assignment_["rpc_mem_mib"] = 1025;  // The node provides 1 GiB.
    observed_hook_ = [this](const Observed& observed) {
        if (observed.last_error == types::ErrorCode::InsufficientMemory) agent_->stop();
    };
    launch();
    run(2s);
    EXPECT_EQ(agent_->observed().last_error, types::ErrorCode::InsufficientMemory);
    EXPECT_EQ(rpc_starts(), 0U);
}

TEST_F(AgentTest, ForkExecUsesDesiredArgumentsAndInheritsScope) {
    assignment_ = desired("rpc_running");
    assignment_["threads"] = 2;
    registration_cores_ = 2;
    heartbeat_hook_ = [](const Json&) {};
    observed_hook_ = [this](const Observed& observed) {
        if (observed.rpc_state != types::RpcState::Running || injected_) return;
        injected_ = true;
        pid_t child = 0;
        pid_t parent = 0;
        int death_signal = 0;
        std::string rdma;
        unsigned int threads = 0;
        std::string host;
        unsigned int port = 0;
        std::string child_group;
        std::ifstream metadata(directory_ / "rpc.log.meta");
        EXPECT_TRUE(static_cast<bool>(metadata >> child >> parent >> death_signal >> rdma >> threads >> host >> port >>
                                      child_group));
        EXPECT_GT(child, 0);
        EXPECT_NE(child, ::getpid());
        EXPECT_EQ(parent, ::getpid());
        EXPECT_EQ(death_signal, SIGKILL);
        EXPECT_EQ(rdma, "1");
        EXPECT_EQ(threads, 2U);
        EXPECT_EQ(host, "127.0.0.1");
        EXPECT_EQ(port, rpc_port_);
        std::ifstream membership("/proc/self/cgroup");
        std::string parent_group;
        std::getline(membership, parent_group);
        EXPECT_FALSE(parent_group.empty());
        EXPECT_EQ(child_group, parent_group);
        agent_->stop();
    };
    launch();
    run();
    EXPECT_TRUE(injected_);
    EXPECT_EQ(rpc_starts(), 1U);
}

TEST_F(AgentTest, RepeatedRpcRunningDoesNotRestartChild) {
    assignment_ = desired("rpc_running");
    heartbeat_hook_ = [](const Json&) {};
    launch();
    check_timer_.expires_after(2500ms);
    check_timer_.async_wait([this](auto error) {
        if (!error) agent_->stop();
    });
    run();
    EXPECT_GE(pulses_.size(), 3U);
    EXPECT_EQ(rpc_starts(), 1U);
    EXPECT_EQ(reason_, ExitReason::Stopped);
}

TEST_F(AgentTest, RpcStoppedDesiredStopsChildWithoutChangingDeployment) {
    assignment_ = desired("rpc_running");
    heartbeat_hook_ = [this](const Json& body) {
        if (body.at("rpc").at("state") == "running" && !injected_) {
            injected_ = true;
            assignment_ = desired("rpc_stopped");
        }
    };
    observed_hook_ = [this](const Observed& observed) {
        if (injected_ && observed.rpc_state == types::RpcState::Stopped) agent_->stop();
    };
    launch();
    run();
    EXPECT_TRUE(injected_);
    EXPECT_EQ(agent_->observed().deployment_id, 1U);
    EXPECT_EQ(agent_->observed().rpc_state, types::RpcState::Stopped);
    EXPECT_EQ(rpc_starts(), 1U);
}

TEST_F(AgentTest, BeginLoadingRejectsWrongDeploymentAndInvalidMemoryPlan) {
    assignment_ = desired("rpc_running");
    heartbeat_hook_ = [](const Json&) {};
    observed_hook_ = [this](const Observed& observed) {
        if (observed.rpc_state != types::RpcState::Running || injected_) return;
        injected_ = true;
        EXPECT_THROW(agent_->begin_loading(2, {.weights_bytes = 1048576}), std::invalid_argument);
        EXPECT_THROW(agent_->begin_loading(1, {}), std::invalid_argument);
        EXPECT_THROW(agent_->begin_loading(1, {.weights_bytes = 67108865}), std::invalid_argument);
        EXPECT_THROW(agent_->begin_loading(1, {.weights_bytes = 67108864, .kv_bytes = 1}), std::invalid_argument);
        EXPECT_FALSE(agent_->observed().loading_memory.has_value());
        agent_->stop();
    };
    launch();
    EXPECT_THROW(agent_->begin_loading(1, {.weights_bytes = 1048576}), std::invalid_argument);
    run();
    EXPECT_TRUE(injected_);
}

TEST_F(AgentTest, LoadingProgressUsesBaselineAndDoesNotExceedOneHundred) {
    assignment_ = desired("rpc_running");
    heartbeat_hook_ = [](const Json&) {};
    auto progress = std::make_shared<std::vector<unsigned int>>();
    auto completed = std::make_shared<bool>(false);
    observed_hook_ = [this, progress, completed](const Observed& observed) {
        if (*completed) return;
        if (observed.rpc_state == types::RpcState::Running && !injected_) {
            injected_ = true;
            agent_->begin_loading(1, {.weights_bytes = 2097152, .kv_bytes = 524288});
            return;
        }
        if (!observed.loading_memory || !observed.measurements.progress_pct) return;
        const auto percent = *observed.measurements.progress_pct;
        if (!progress->empty() && progress->back() == percent) return;
        progress->push_back(percent);
        EXPECT_EQ(observed.loading_memory->base_bytes, 1048576U);
        EXPECT_EQ(observed.loading_memory->layers.weights_bytes, 2097152U);
        EXPECT_EQ(observed.loading_memory->layers.kv_bytes, 524288U);
        if (percent == 0) {
            EXPECT_EQ(observed.rpc_state, types::RpcState::Loading);
            write("memory.current", "2097152\n");
        } else if (percent == 50) {
            EXPECT_EQ(observed.rpc_state, types::RpcState::Loading);
            EXPECT_NO_THROW(agent_->begin_loading(1, {.weights_bytes = 2097152, .kv_bytes = 524288}));
            EXPECT_THROW(agent_->begin_loading(1, {.weights_bytes = 1048576}), std::invalid_argument);
            EXPECT_EQ(agent_->observed().loading_memory->base_bytes, 1048576U);
            // Превышение ожидаемого объёма не должно давать прогресс больше 100%.
            write("memory.current", "4194304\n");
            write("memory.peak", "4194304\n");
        } else if (percent == 100) {
            EXPECT_EQ(observed.rpc_state, types::RpcState::Running);
            *completed = true;
            write("memory.current", "524288\n");
            check_timer_.expires_after(750ms);
            check_timer_.async_wait([this](auto error) {
                if (error) return;
                const auto snapshot = agent_->observed();
                EXPECT_EQ(snapshot.memory_current, 524288U);
                EXPECT_EQ(snapshot.rpc_state, types::RpcState::Running);
                EXPECT_EQ(snapshot.measurements.progress_pct, 100U);
                agent_->update_measurements({.cpu_score = 1.0, .bandwidth_Bps = 0, .progress_pct = 25});
                EXPECT_EQ(agent_->observed().rpc_state, types::RpcState::Running);
                EXPECT_EQ(agent_->observed().measurements.progress_pct, 100U);
                agent_->stop();
            });
        }
    };
    launch();
    run();
    EXPECT_EQ(*progress, (std::vector<unsigned int>{0, 50, 100}));
    EXPECT_EQ(reason_, ExitReason::Stopped);
}

TEST_F(AgentTest, NewDeploymentCanLoadAfterPreviousDeploymentCompleted) {
    assignment_ = desired("rpc_running");
    heartbeat_hook_ = [](const Json&) {};
    observed_hook_ = [this](const Observed& observed) {
        if (observed.rpc_state != types::RpcState::Running) return;
        if (observed.deployment_id == 1 && !injected_) {
            injected_ = true;
            agent_->begin_loading(1, {.weights_bytes = 1048576});
            agent_->update_measurements({.cpu_score = 1.0, .bandwidth_Bps = 0, .progress_pct = 100});
            assignment_ = desired("rpc_running", 2);
        } else if (observed.deployment_id == 2) {
            EXPECT_FALSE(observed.measurements.progress_pct.has_value());
            agent_->begin_loading(2, {.weights_bytes = 1048576});
            EXPECT_EQ(agent_->observed().rpc_state, types::RpcState::Loading);
            EXPECT_EQ(agent_->observed().measurements.progress_pct, 0U);
            agent_->stop();
        }
    };
    launch();
    run();
    EXPECT_TRUE(injected_);
    EXPECT_EQ(rpc_starts(), 2U);
    EXPECT_EQ(reason_, ExitReason::Stopped);
}

TEST_F(AgentTest, RpcStdoutAndStderrAreWrittenToConfiguredFile) {
    assignment_ = desired("rpc_running");
    heartbeat_hook_ = [](const Json&) {};
    observed_hook_ = [this](const Observed& observed) {
        if (observed.rpc_state != types::RpcState::Running || injected_) return;
        injected_ = true;
        agent_->stop();
    };
    launch();
    run();
    ASSERT_TRUE(injected_);
    std::ifstream output(directory_ / "rpc-output.log");
    ASSERT_TRUE(output.is_open());
    const std::string contents{std::istreambuf_iterator<char>(output), std::istreambuf_iterator<char>()};
    EXPECT_EQ(contents, "rpc stdout marker\nrpc stderr marker\n");
}

TEST_F(AgentTest, ChangedDeploymentCancelsMeasureAndDiscardsItsResult) {
    auto state = std::make_shared<PendingMeasure>();
    measure_callback_ = [this, state](std::stop_token token) { return pending_measure(state, std::move(token)); };
    heartbeat_hook_ = [this, state](const Json&) {
        if (state->started) assignment_ = desired("noop", 2);
    };
    launch();
    check_timer_.expires_after(1500ms);
    check_timer_.async_wait([this](auto error) {
        if (!error) agent_->stop();
    });
    run();
    EXPECT_TRUE(state->started);
    EXPECT_TRUE(state->cancelled);
    EXPECT_TRUE(state->finished);
    EXPECT_EQ(measures_, 1U);
    EXPECT_EQ(agent_->observed().deployment_id, 2U);
    EXPECT_EQ(agent_->observed().measurements.cpu_score, 0.0);
}

TEST_F(AgentTest, PendingMeasureSurvivesIdleHeartbeatReply) {
    auto state = std::make_shared<PendingMeasure>();
    measure_callback_ = [this, state](std::stop_token token) { return pending_measure(state, std::move(token)); };
    reply_state_ = "idle";
    heartbeat_hook_ = [this](const Json&) {
        if (pulses_.size() == 2) {
            EXPECT_EQ(agent_->observed().node_state, types::NodeState::Measuring);
            agent_->stop();
        }
    };
    launch();
    run();
    EXPECT_EQ(measures_, 1U);
}

TEST_F(AgentTest, StopRequestsCancellationOfPendingMeasure) {
    auto state = std::make_shared<PendingMeasure>();
    measure_callback_ = [this, state](std::stop_token token) { return pending_measure(state, std::move(token)); };
    heartbeat_hook_ = [](const Json&) {};
    launch();
    check_timer_.expires_after(100ms);
    check_timer_.async_wait([this, state](auto error) {
        if (error) return;
        EXPECT_TRUE(state->started);
        agent_->stop();
    });
    run();
    EXPECT_TRUE(state->cancelled);
    EXPECT_EQ(reason_, ExitReason::Stopped);
    EXPECT_EQ(agent_->observed().measurements.cpu_score, 0.0);
}

TEST_F(AgentTest, RepeatedLeaveKillsRpcWithoutWaitingForPermission) {
    assignment_ = desired("rpc_running");
    allow_leave_ = false;
    heartbeat_hook_ = [](const Json&) {};
    observed_hook_ = [this](const Observed& observed) {
        if (observed.rpc_state != types::RpcState::Running || injected_) return;
        injected_ = true;
        const auto pid = rpc_pid();
        if (!pid.has_value()) {
            FAIL() << "Нет pid RPC";
        }
        watched_rpc_ = static_cast<int>(::syscall(SYS_pidfd_open, *pid, 0));
        ASSERT_GE(watched_rpc_, 0);
        agent_->request_leave();
        check_timer_.expires_after(300ms);
        check_timer_.async_wait([this](auto error) {
            if (error) return;
            EXPECT_TRUE(leave_received_);
            EXPECT_FALSE(reason_.has_value());
            EXPECT_EQ(agent_->observed().rpc_state, types::RpcState::Running);
            agent_->request_leave();
            // RPC игнорирует SIGTERM: повторный выход должен сразу послать SIGKILL.
            pollfd ready{watched_rpc_, POLLIN, 0};
            EXPECT_EQ(::poll(&ready, 1, 1000), 1);
        });
    };
    launch();
    run();
    EXPECT_TRUE(leave_received_);
    EXPECT_EQ(leave_requests_, 1U);
    EXPECT_EQ(reason_, ExitReason::Left);
    EXPECT_EQ(agent_->observed().rpc_state, types::RpcState::Stopped);
    EXPECT_EQ(rpc_starts(), 1U);
}

TEST_F(AgentTest, RejectsMismatchedBinaryHashBeforeRegistration) {
    binary_hash_override_ = std::string(64, '0');
    EXPECT_THROW(launch(), std::invalid_argument);
    io_.poll();
    EXPECT_EQ(join_requests_, 0U);
    EXPECT_EQ(rpc_starts(), 0U);
}

TEST_F(AgentTest, RevokedAuthTokenStopsRpcAndReportsAuthFailure) {
    assignment_ = desired("rpc_running");
    heartbeat_hook_ = [](const Json&) {};
    observed_hook_ = [this](const Observed& observed) {
        if (observed.rpc_state != types::RpcState::Running || injected_) return;
        injected_ = true;
        EXPECT_TRUE(auth_store_->revoke(credentials_.session.node_id));
    };
    launch();
    run();
    EXPECT_TRUE(injected_);
    EXPECT_EQ(reason_, ExitReason::InitiatorLost);
    EXPECT_EQ(agent_->observed().last_error, types::ErrorCode::AuthFailed);
    EXPECT_EQ(agent_->observed().rpc_state, types::RpcState::Stopped);
    EXPECT_EQ(rpc_starts(), 1U);
    std::ifstream journal(directory_ / "agent.jsonl");
    ASSERT_TRUE(journal.is_open());
    bool auth_error_logged = false;
    for (std::string line; std::getline(journal, line);) {
        EXPECT_EQ(line.find(credentials_.token), std::string::npos);
        const auto entry = Json::parse(line);
        if (entry.at("event") == "agent_error" && entry.at("code") == "auth_failed") auth_error_logged = true;
    }
    EXPECT_TRUE(auth_error_logged);
}

TEST_F(AgentTest, UnreachableInitiatorDoesNotReportARegistrationRejection) {
    asio::ip::tcp::acceptor reserved(io_);
    reserved.open(asio::ip::tcp::v4());
    reserved.bind({asio::ip::address_v4::loopback(), 0});
    launch(net::Endpoint{"127.0.0.1", reserved.local_endpoint().port()});
    run(3s);
    EXPECT_EQ(reason_, ExitReason::RegistrationFailed);
    EXPECT_FALSE(agent_->observed().last_error);
    EXPECT_EQ(join_requests_, 0U);
}

TEST_F(AgentTest, RejectedRegistrationPreservesAuthFailure) {
    registration_status_ = 401;
    launch();
    run();
    EXPECT_EQ(reason_, ExitReason::RegistrationFailed);
    EXPECT_EQ(agent_->observed().last_error, types::ErrorCode::AuthFailed);
    EXPECT_EQ(rpc_starts(), 0U);
}

struct RegistrationFailure {
    unsigned int status;
    std::string_view body;
    types::ErrorCode expected;
};
class AgentRegistrationErrorTest : public AgentTest, public ::testing::WithParamInterface<RegistrationFailure> {};

TEST_P(AgentRegistrationErrorTest, ReportsInitiatorErrorToObservedCallback) {
    const auto& scenario = GetParam();
    registration_status_ = scenario.status;
    registration_body_ = scenario.body;
    const auto expected = scenario.expected;
    observed_hook_ = [this, expected](const Observed& observed) {
        if (observed.last_error == expected) injected_ = true;
    };
    launch();
    run();
    EXPECT_EQ(reason_, ExitReason::RegistrationFailed);
    EXPECT_EQ(agent_->observed().last_error, expected);
    EXPECT_TRUE(injected_);
    EXPECT_EQ(join_requests_, 1U);
    EXPECT_EQ(rpc_starts(), 0U);
}

INSTANTIATE_TEST_SUITE_P(
    RegistrationErrors, AgentRegistrationErrorTest,
    ::testing::Values(
        RegistrationFailure{409, R"({"error":{"code":"node_incompatible"}})", types::ErrorCode::NodeIncompatible},
        RegistrationFailure{409, R"({"error":{"code":"rpc_version_mismatch"}})", types::ErrorCode::RpcVersionMismatch},
        RegistrationFailure{409, R"({"error":{"code":"insufficient_memory"}})", types::ErrorCode::InsufficientMemory},
        RegistrationFailure{503, R"({"error":{"code":"cgroup_unavailable"}})", types::ErrorCode::CgroupUnavailable},
        RegistrationFailure{403, R"({"error":{"code":"disbanded"}})", types::ErrorCode::Disbanded},
        RegistrationFailure{401, R"({"error":{"code":"auth_failed"}})", types::ErrorCode::AuthFailed},
        RegistrationFailure{400, R"({"error":{"code":"unknown_error"}})", types::ErrorCode::ProtocolError},
        RegistrationFailure{503, "not json", types::ErrorCode::ProtocolError},
        RegistrationFailure{400, R"({"error":{"code":123}})", types::ErrorCode::ProtocolError}));

TEST_F(AgentTest, LogsLifecycleWithSessionIdsAndWithoutTokenOrRpcOutput) {
    assignment_ = desired("rpc_running");
    heartbeat_hook_ = [](const Json&) {};
    observed_hook_ = [this](const Observed& observed) {
        if (observed.rpc_state != types::RpcState::Running || injected_) return;
        injected_ = true;
        agent_->stop();
    };
    launch();
    run();
    std::ifstream journal(directory_ / "agent.jsonl");
    ASSERT_TRUE(journal.is_open());
    std::vector<std::string> events;
    for (std::string line; std::getline(journal, line);) {
        EXPECT_LE(line.size() + 1, 4096U);
        EXPECT_EQ(line.find(credentials_.token), std::string::npos);
        EXPECT_EQ(line.find("rpc stdout marker"), std::string::npos);
        EXPECT_EQ(line.find("rpc stderr marker"), std::string::npos);
        const auto entry = Json::parse(line);
        EXPECT_EQ(entry.at("swarm_id"), "00000000-0000-4000-8000-000000000001");
        EXPECT_EQ(entry.at("node_id"), "00000000-0000-4000-8000-000000000002");
        EXPECT_TRUE(entry.contains("timestamp"));
        EXPECT_TRUE(entry.contains("ts_mono_ns"));
        events.push_back(entry.at("event").get<std::string>());
    }
    EXPECT_NE(std::ranges::find(events, "agent_registered"), events.end());
    EXPECT_NE(std::ranges::find(events, "rpc_starting"), events.end());
    EXPECT_NE(std::ranges::find(events, "rpc_running"), events.end());
    EXPECT_NE(std::ranges::find(events, "rpc_stopped"), events.end());
    EXPECT_NE(std::ranges::find(events, "agent_left"), events.end());
}

TEST_F(AgentTest, DisbandAcknowledgesNewDeploymentAfterStoppingOldRpc) {
    check_terminal_assignment("disband", ExitReason::Disbanded);
}

TEST_F(AgentTest, LeaveAllowedAcknowledgesNewDeploymentAfterStoppingOldRpc) {
    check_terminal_assignment("leave_allowed", ExitReason::Left);
}

TEST_F(AgentTest, RejectsChangedCpuBackendBeforeRegistration) {
    write("libggml-cpu-test.so", "changed CPU backend\n");
    EXPECT_THROW(launch(), std::invalid_argument);
    io_.poll();
    EXPECT_EQ(join_requests_, 0U);
    EXPECT_EQ(rpc_starts(), 0U);
}

TEST_F(AgentTest, RejectsMissingCpuBackendBeforeRegistration) {
    ASSERT_TRUE(std::filesystem::remove(directory_ / "libggml-cpu-test.so"));
    EXPECT_THROW(launch(), std::invalid_argument);
    io_.poll();
    EXPECT_EQ(join_requests_, 0U);
    EXPECT_EQ(rpc_starts(), 0U);
}

TEST_F(AgentTest, RejectsUnexpectedCpuBackendBeforeRegistration) {
    write("libggml-cpu-extra.so", "unexpected CPU backend\n");
    EXPECT_THROW(launch(), std::invalid_argument);
    io_.poll();
    EXPECT_EQ(join_requests_, 0U);
    EXPECT_EQ(rpc_starts(), 0U);
}

TEST_F(AgentTest, RejectsMissingCpuBackendManifestBeforeRegistration) {
    backend_hashes_.clear();
    EXPECT_THROW(launch(), std::invalid_argument);
    io_.poll();
    EXPECT_EQ(join_requests_, 0U);
    EXPECT_EQ(rpc_starts(), 0U);
}

}  // namespace
}  // namespace swarm::agent
