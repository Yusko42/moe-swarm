#include "engine/engine.hpp"

#include <linux/wait.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <boost/asio/bind_cancellation_slot.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/posix/stream_descriptor.hpp>
#include <boost/asio/redirect_error.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <chrono>
#include <csignal>
#include <utility>
#include <vector>

#include "net/http_client.hpp"
#include "process/process.hpp"

namespace swarm::initiator::engine {
namespace {

using std::chrono::milliseconds;

constexpr auto kStopGrace = std::chrono::seconds{2};
constexpr auto kPollInterval = milliseconds{50};
constexpr auto kHealthPollInterval = milliseconds{250};
constexpr auto kPidfdIdType = static_cast<idtype_t>(P_PIDFD);

// build_args returns [executable, flags...] per the §14.1 reference test.
// process::ChildProcess::spawn() prepends executable itself — strip argv[0].
std::vector<std::string> flags_for_spawn(const LaunchConfig& config, const std::filesystem::path& executable) {
    auto args = build_args(config, executable);
    if (!args.empty()) {
        args.erase(args.begin());
    }
    return args;
}

}  // namespace

struct Engine::Impl {
    Impl(EventLoop& event_loop, std::filesystem::path exe)
        : loop(event_loop), http_client(event_loop.ioc()), executable(std::move(exe)) {}

    EventLoop& loop;
    net::HttpClient http_client;
    std::filesystem::path executable;
    boost::asio::cancellation_signal monitor_cancel;

    std::optional<process::ChildProcess> child;
    LaunchConfig config;
    std::atomic<types::RpcState> state{types::RpcState::Absent};
    std::atomic<bool> expected_stop{false};
    std::optional<EngineError> last_error;

    [[nodiscard]] net::Endpoint endpoint() const { return {config.host, config.port}; }

    void on_process_exit(process::ExitStatus status) {
        if (expected_stop.load()) {
            return;  // explicit stop() — handles state itself
        }
        const auto current = state.load();
        if (current != types::RpcState::Starting && current != types::RpcState::Running) {
            return;
        }
        if (status.kind == process::ExitStatus::Kind::Signaled && status.value == SIGKILL) {
            last_error = EngineError::ProcessKilled;
        } else {
            last_error = EngineError::ProcessCrashed;
        }
        state.store(types::RpcState::Failed);
    }

    boost::asio::awaitable<void> monitor_process() {
        if (!child.has_value() || child->pidfd() < 0) {
            co_return;
        }

        // stream_descriptor owns the fd, but we call release() before exit
        // to keep pidfd valid for ChildProcess::wait().
        boost::asio::posix::stream_descriptor sd{loop.ioc(), child->pidfd()};

        while (true) {
            const auto current = state.load();
            if (current != types::RpcState::Starting && current != types::RpcState::Running) {
                sd.release();
                co_return;
            }

            // Event-driven wait: pidfd becomes readable when process exits.
            // Cancellation via monitor_cancel (called from stop()).
            boost::system::error_code ec;
            co_await sd.async_wait(
                boost::asio::posix::stream_descriptor::wait_read,
                boost::asio::bind_cancellation_slot(monitor_cancel.slot(),
                                                    boost::asio::redirect_error(boost::asio::use_awaitable, ec)));

            if (ec) {
                sd.release();
                co_return;  // Cancelled (from stop()) or error
            }

            // pidfd readable -> process exited
            siginfo_t info{};
            const int rv = TEMP_FAILURE_RETRY(
                waitid(kPidfdIdType, static_cast<id_t>(child->pidfd()), &info, WEXITED | WNOHANG | WNOWAIT));

            if (rv < 0) {
                sd.release();
                co_return;  // ECHILD or other error
            }

            if (info.si_pid != 0) {
                process::ExitStatus st;
                st.kind = info.si_code == CLD_EXITED ? process::ExitStatus::Kind::Exited
                                                     : process::ExitStatus::Kind::Signaled;
                st.value = info.si_status;
                sd.release();
                on_process_exit(st);
                co_return;
            }

            // Spurious wakeup (rare but possible) — continue waiting
        }
    }
};

Engine::Engine(EventLoop& loop, std::filesystem::path executable)
    : impl_(std::make_shared<Impl>(loop, std::move(executable))) {}

Engine::~Engine() {
    if (impl_ && impl_->child.has_value()) {
        // Sync fallback if the user forgot to co_await stop().
        impl_->child->stop();
    }
}

tl::expected<void, EngineError> Engine::start(const LaunchConfig& config) {
    const auto current = impl_->state.load();
    if (current == types::RpcState::Starting || current == types::RpcState::Loading ||
        current == types::RpcState::Running) {
        return tl::unexpected{EngineError::AlreadyRunning};
    }

    impl_->config = config;

    try {
        impl_->child = process::ChildProcess::spawn(process::Role::Engine, impl_->executable.string(),
                                                    flags_for_spawn(config, impl_->executable));
    } catch (const std::system_error&) {
        return tl::unexpected{EngineError::SpawnFailed};
    }

    impl_->state.store(types::RpcState::Starting);
    impl_->expected_stop.store(false);
    impl_->last_error.reset();

    boost::asio::co_spawn(
        impl_->loop.ioc(), [impl = impl_]() -> boost::asio::awaitable<void> { co_await impl->monitor_process(); },
        boost::asio::detached);

    return {};
}

boost::asio::awaitable<tl::expected<void, EngineError>> Engine::wait_ready(milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;

    while (std::chrono::steady_clock::now() < deadline) {
        if (impl_->state.load() == types::RpcState::Failed) {
            co_return tl::unexpected{impl_->last_error.value_or(EngineError::ProcessCrashed)};
        }

        net::Request req;
        req.method = net::HttpMethod::Get;
        req.path = "/health";
        try {
            const auto resp = co_await impl_->http_client.request(impl_->endpoint(), req);
            if (resp.status == 200) {
                impl_->state.store(types::RpcState::Running);
                co_return tl::expected<void, EngineError>{};
            }
            // 503 — still loading; continue polling.
        } catch (const std::system_error&) {
            if (impl_->state.load() == types::RpcState::Failed) {
                co_return tl::unexpected{impl_->last_error.value_or(EngineError::ProcessCrashed)};
            }
        }

        const auto remaining = std::chrono::duration_cast<milliseconds>(deadline - std::chrono::steady_clock::now());
        if (remaining <= milliseconds{0}) {
            break;
        }
        boost::asio::steady_timer timer{impl_->loop.ioc()};
        timer.expires_after(std::min(kHealthPollInterval, remaining));
        boost::system::error_code ec;
        co_await timer.async_wait(boost::asio::redirect_error(boost::asio::use_awaitable, ec));
        if (ec) {
            break;
        }
    }

    co_return tl::unexpected{EngineError::ReadyTimeout};
}

boost::asio::awaitable<void> Engine::stop() {
    const auto current = impl_->state.load();
    if (current == types::RpcState::Absent || current == types::RpcState::Stopped) {
        co_return;
    }
    if (!impl_->child.has_value()) {
        co_return;
    }

    impl_->monitor_cancel.emit(boost::asio::cancellation_type::all);
    impl_->expected_stop.store(true);
    impl_->state.store(types::RpcState::Stopping);
    impl_->last_error.reset();

    if (impl_->child->pidfd() < 0) {
        impl_->state.store(types::RpcState::Stopped);
        co_return;
    }

    ::kill(impl_->child->pid(), SIGTERM);

    auto deadline = std::chrono::steady_clock::now() + kStopGrace;
    bool exited = false;
    while (std::chrono::steady_clock::now() < deadline) {
        siginfo_t info{};
        if (TEMP_FAILURE_RETRY(waitid(kPidfdIdType, static_cast<id_t>(impl_->child->pidfd()), &info,
                                      WEXITED | WNOHANG | WNOWAIT)) == 0 &&
            info.si_pid != 0) {
            exited = true;
            break;
        }
        boost::asio::steady_timer timer{impl_->loop.ioc()};
        timer.expires_after(kPollInterval);
        boost::system::error_code ec;
        co_await timer.async_wait(boost::asio::redirect_error(boost::asio::use_awaitable, ec));
        if (ec) {
            break;
        }
    }

    if (!exited && impl_->child->pidfd() >= 0) {
        ::kill(impl_->child->pid(), SIGKILL);
        for (int i = 0; i < 20; ++i) {
            siginfo_t info{};
            if (TEMP_FAILURE_RETRY(waitid(kPidfdIdType, static_cast<id_t>(impl_->child->pidfd()), &info,
                                          WEXITED | WNOHANG | WNOWAIT)) == 0 &&
                info.si_pid != 0) {
                break;
            }
            boost::asio::steady_timer timer{impl_->loop.ioc()};
            timer.expires_after(kPollInterval);
            boost::system::error_code ec;
            co_await timer.async_wait(boost::asio::redirect_error(boost::asio::use_awaitable, ec));
            if (ec) {
                break;
            }
        }
    }

    if (impl_->child->pidfd() >= 0) {
        impl_->child->wait();  // reap, closes pidfd
    }
    impl_->state.store(types::RpcState::Stopped);
    impl_->last_error.reset();
}

EngineStatus Engine::status() const {
    EngineStatus st;
    st.rpc_state = impl_->state.load();
    st.port = impl_->config.port;
    st.deployment_id = impl_->config.deployment_id;
    st.last_error = impl_->last_error;
    return st;
}

std::unique_ptr<dispatcher::GenerationHandle> Engine::start_generation(const dispatcher::GenerationRequest&,
                                                                       dispatcher::GenerationCallbacks) {
    return nullptr;  // not inplemented yet
}

void Engine::estimate_context(const nlohmann::json&, dispatcher::EngineGateway::EstimateCallback callback) {
    callback(std::nullopt, types::ErrorCode::ModelNotStarted);  // not inplemented yet
}

}  // namespace swarm::initiator::engine