#include "engine/engine.hpp"

#include <sys/wait.h>
// Include after sys/wait.h: older glibc omits P_PIDFD, and Linux defines the wait IDs as macros.
#include <linux/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <boost/asio/bind_cancellation_slot.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/posix/stream_descriptor.hpp>
#include <boost/asio/redirect_error.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <limits>
#include <utility>
#include <vector>

#include "engine/completion_stream.hpp"
#include "engine/generation_handle.hpp"
#include "engine/generation_state.hpp"
#include "net/error.hpp"
#include "net/http_client.hpp"
#include "process/process.hpp"

namespace swarm::initiator::engine {

namespace {
using std::chrono::milliseconds;
constexpr auto kStopGrace = std::chrono::seconds{2};
constexpr auto kPollInterval = milliseconds{50};
constexpr auto kHealthPollInterval = milliseconds{250};
constexpr auto kPidfdIdType = static_cast<idtype_t>(P_PIDFD);
constexpr std::size_t kMaxErrorBodyBytes =
    std::size_t{64} * 1024;  // Cap for reading a non-200 response body (error JSON is small).

// build_args returns [executable, flags...] per the §14.1 reference test.
// process::ChildProcess::spawn() prepends executable itself — strip argv[0].
std::vector<std::string> flags_for_spawn(const LaunchConfig& config, const std::filesystem::path& executable) {
    auto args = build_args(config, executable);
    if (!args.empty()) {
        args.erase(args.begin());
    }
    return args;
}

// Non-blocking check whether the child process has already exited.
// Uses waitid(WNOWAIT) — doesn't reap, safe to call multiple times and
// alongside the monitor coroutine (which also uses WNOWAIT).
// Returns nullopt if process is still alive (or pidfd unavailable).
[[nodiscard]] std::optional<EngineError> peek_process_death(const process::ChildProcess& child) {
    if (child.pidfd() < 0) {
        return std::nullopt;
    }
    siginfo_t info{};
    const int rv =
        TEMP_FAILURE_RETRY(waitid(kPidfdIdType, static_cast<id_t>(child.pidfd()), &info, WEXITED | WNOHANG | WNOWAIT));
    if (rv != 0 || info.si_pid == 0) {
        return std::nullopt;
    }
    const bool oom = (info.si_code != CLD_EXITED && info.si_status == SIGKILL);
    return oom ? EngineError::ProcessKilled : EngineError::ProcessCrashed;
}

[[nodiscard]] net::Request make_json_post(std::string_view path, const nlohmann::json& body) {
    net::Request req;
    req.method = net::HttpMethod::Post;
    req.path = std::string{path};
    req.headers.set("Content-Type", "application/json");
    req.body = body.dump();
    return req;
}

[[nodiscard]] tl::expected<std::string, EngineError> extract_prompt(const nlohmann::json& resp) {
    if (!resp.is_object()) {
        return tl::unexpected{EngineError::MalformedResponse};
    }
    const auto it = resp.find("prompt");
    if (it == resp.end() || !it->is_string()) {
        return tl::unexpected{EngineError::MalformedResponse};
    }
    return it->get<std::string>();
}

[[nodiscard]] tl::expected<types::ContextTokens, EngineError> extract_token_count(const nlohmann::json& resp) {
    if (!resp.is_object()) {
        return tl::unexpected{EngineError::MalformedResponse};
    }
    const auto it = resp.find("tokens");
    if (it == resp.end() || !it->is_array()) {
        return tl::unexpected{EngineError::MalformedResponse};
    }
    const auto size = it->size();
    if (size > std::numeric_limits<types::ContextTokens>::max()) {
        return tl::unexpected{EngineError::MalformedResponse};
    }
    return static_cast<types::ContextTokens>(size);
}

[[nodiscard]] net::ClientConfig make_engine_client_config() {
    // Engine talks to llama-server on loopback. Default ClientConfig
    // (response 2 s, idle 30 s) is too short for a 8k prompt: prompt
    // evaluation ~108 s, between-batch gaps up to 33 s (Э-2.1).
    net::ClientConfig cfg;
    cfg.connect_timeout = std::chrono::milliseconds{1000};
    cfg.response_timeout = std::chrono::seconds{180};
    cfg.idle_timeout = std::chrono::seconds{180};
    return cfg;
}

struct PreparedPrompt {
    std::string prompt;
    types::ContextTokens input_tokens;
};

struct GenerationContext {
    bool terminal_emitted = false;
    std::shared_ptr<GenerationState> state;
    dispatcher::GenerationCallbacks callbacks;
    std::uint64_t generation_epoch = 0;

    void emit_error(EngineError err, std::optional<types::ContextTokens> input = std::nullopt,
                    std::optional<types::ContextTokens> limit = std::nullopt) {
        emit_protocol_error(to_error_code(err), std::string{to_string(err)}, input, limit);
    }

    void emit_protocol_error(types::ErrorCode code, std::string message,
                             std::optional<types::ContextTokens> input = std::nullopt,
                             std::optional<types::ContextTokens> limit = std::nullopt) {
        if (terminal_emitted || state->cancelled.load()) {
            return;
        }
        terminal_emitted = true;
        if (callbacks.on_error) {
            callbacks.on_error(dispatcher::GenerationFailure{
                .code = code,
                .message = std::move(message),
                .input_tokens = input,
                .limit = limit,
                .generation_epoch = generation_epoch,
            });
        }
    }

    void emit_done(const DoneInfo& done) {
        if (terminal_emitted) {
            return;
        }
        terminal_emitted = true;
        if (callbacks.on_done) {
            callbacks.on_done(dispatcher::GenerationDone{
                .reason = done.reason,
                .output_tokens = done.output_tokens,
                .context_tokens = done.context_tokens,
                .predicted_tok_s = done.predicted_tok_s,
                .timings = done.timings,
                .generation_epoch = generation_epoch,
                .max_new_tokens_reached = done.max_new_tokens_reached,
            });
        }
    }

    void emit_done_stopped() {
        if (terminal_emitted) {
            return;
        }
        terminal_emitted = true;
        if (callbacks.on_done) {
            callbacks.on_done(dispatcher::GenerationDone{
                .reason = types::DoneReason::Stopped,
                .output_tokens = 0,
                .context_tokens = 0,
                .predicted_tok_s = 0.0,
                .timings = std::nullopt,
                .generation_epoch = generation_epoch,
            });
        }
    }
};

[[nodiscard]] boost::asio::awaitable<tl::expected<PreparedPrompt, EngineError>> prepare_prompt(
    net::HttpClient& client, const net::Endpoint& endpoint, const nlohmann::json& input_json,
    boost::asio::cancellation_slot cancel_slot) {
    // If input_json is an object with a "messages" field, extract it. Otherwise, assume it is the array itself.
    nlohmann::json messages_to_send;
    if (input_json.is_object() && input_json.contains("messages")) {
        messages_to_send = input_json["messages"];
    } else {
        messages_to_send = input_json;
    }

    net::RequestOptions opts;
    opts.cancel = cancel_slot;

    const auto tmpl_req = make_json_post("/apply-template", {{"messages", messages_to_send}});
    const auto tmpl_resp = co_await client.request(endpoint, tmpl_req, opts);
    if (tmpl_resp.status != 200) {
        co_return tl::unexpected{tmpl_resp.status >= 500 ? EngineError::HttpServerError : EngineError::HttpClientError};
    }
    const auto tmpl_json = nlohmann::json::parse(tmpl_resp.body, nullptr, false);
    if (tmpl_json.is_discarded() || !tmpl_json.is_object()) {
        co_return tl::unexpected{EngineError::MalformedResponse};
    }
    const auto prompt_opt = extract_prompt(tmpl_json);
    if (!prompt_opt) {
        co_return tl::unexpected{prompt_opt.error()};
    }

    const auto tok_req = make_json_post("/tokenize", {{"content", *prompt_opt}, {"add_special", false}});
    const auto tok_resp = co_await client.request(endpoint, tok_req, opts);
    if (tok_resp.status != 200) {
        co_return tl::unexpected{tok_resp.status >= 500 ? EngineError::HttpServerError : EngineError::HttpClientError};
    }
    const auto tok_json = nlohmann::json::parse(tok_resp.body, nullptr, false);
    if (tok_json.is_discarded() || !tok_json.is_object()) {
        co_return tl::unexpected{EngineError::MalformedResponse};
    }
    const auto tokens_opt = extract_token_count(tok_json);
    if (!tokens_opt) {
        co_return tl::unexpected{tokens_opt.error()};
    }

    co_return PreparedPrompt{.prompt = *prompt_opt, .input_tokens = *tokens_opt};
}

[[nodiscard]] boost::asio::awaitable<tl::expected<void, EngineError>> stream_generation(
    net::HttpClient& client, const net::Endpoint& endpoint, const std::string& prompt, CompletionBudget budget,
    boost::asio::cancellation_slot cancel_slot, GenerationContext& ctx) {
    net::RequestOptions opts;
    opts.cancel = cancel_slot;

    const auto comp_body =
        nlohmann::json{{"prompt", prompt}, {"stream", true}, {"n_predict", budget.max_tokens}, {"temperature", 0}};
    const auto comp_req = make_json_post("/completion", comp_body);
    auto stream = co_await client.stream(endpoint, comp_req, opts);

    // Non-200 head: llama-server refused before any SSE chunk. Classify
    // and emit here — no further layer can refine (no monitor role here).
    const auto head_status = static_cast<int>(stream.head().status);
    if (head_status != 200) {
        std::string body;
        while (true) {
            const auto chunk = co_await stream.read_chunk();
            if (!chunk.has_value()) {
                break;
            }
            if (body.size() + chunk->size() > kMaxErrorBodyBytes) {
                body += chunk->substr(0, kMaxErrorBodyBytes - body.size());
                break;
            }
            body += *chunk;
        }
        stream.close();

        if (head_status >= 500) {
            ctx.emit_error(EngineError::HttpServerError);
            co_return tl::expected<void, EngineError>{};
        }
        if (head_status == 400) {
            const auto json = nlohmann::json::parse(body, nullptr, false);
            if (!json.is_discarded()) {
                const auto info = parse_error_response(json);
                const bool has_context = info.input_tokens.has_value() && info.limit.has_value();
                const bool has_error = !info.message.empty() || has_context;
                if (has_error) {
                    ctx.emit_protocol_error(has_context ? types::ErrorCode::TooLong : types::ErrorCode::EngineCrashed,
                                            info.message, info.input_tokens, info.limit);
                    co_return tl::expected<void, EngineError>{};
                }
            }
        }
        ctx.emit_error(EngineError::HttpClientError);
        co_return tl::expected<void, EngineError>{};
    }

    CompletionStream parser{budget};
    while (true) {
        if (ctx.state->cancelled.load()) {
            stream.close();
            co_return tl::expected<void, EngineError>{};
        }
        const auto chunk = co_await stream.read_chunk();
        if (!chunk.has_value()) {
            break;
        }
        if (auto feed_result = parser.feed(*chunk); !feed_result) {
            stream.close();
            co_return tl::unexpected{feed_result.error()};
        }
        while (true) {
            const auto next = parser.next();
            if (std::get_if<NoEvent>(&next)) {
                break;
            }
            if (const auto* err = std::get_if<EngineError>(&next)) {
                stream.close();
                co_return tl::unexpected{*err};
            }
            if (const auto* info = std::get_if<ErrorInfo>(&next)) {
                stream.close();
                const bool has_context = info->input_tokens.has_value() && info->limit.has_value();
                ctx.emit_protocol_error(has_context ? types::ErrorCode::TooLong : types::ErrorCode::EngineCrashed,
                                        info->message, info->input_tokens, info->limit);
                co_return tl::expected<void, EngineError>{};
            }
            if (const auto* tok = std::get_if<TokenText>(&next)) {
                if (!tok->text.empty() && ctx.callbacks.on_token) {
                    ctx.callbacks.on_token(tok->text);
                }
                continue;
            }
            if (const auto* done = std::get_if<DoneInfo>(&next)) {
                stream.close();
                ctx.emit_done(*done);
                co_return tl::expected<void, EngineError>{};
            }
        }
    }

    const auto fin = parser.finish();
    if (!fin) {
        co_return tl::unexpected{fin.error()};
    }
    co_return tl::unexpected{EngineError::ConnectionFailed};
}

}  // namespace

struct Engine::Impl {
    struct PlacementSession {
        std::uint64_t generation = 0;
        types::DeploymentId deployment_id = 0;
        bool diagnostics_enabled = false;
        bool stopped = false;
        PlacementLogParser parser;
        boost::asio::cancellation_signal output_cancel;
        boost::asio::cancellation_signal monitor_cancel;
    };

    Impl(EventLoop& event_loop, std::filesystem::path exe)
        : loop(event_loop), http_client(event_loop.ioc(), make_engine_client_config()), executable(std::move(exe)) {}

    EventLoop& loop;
    net::HttpClient http_client;
    std::filesystem::path executable;
    std::string spawn_error;
    std::optional<process::ChildProcess> child;
    LaunchConfig config;
    std::atomic<types::RpcState> state{types::RpcState::Absent};
    std::atomic<bool> expected_stop{false};
    std::atomic<std::uint64_t> next_epoch{1};
    std::optional<EngineError> last_error;

    // Placement diagnostics belong to exactly one spawned process generation.
    // The session is shared with the output-drain coroutine and fenced on
    // stop/restart/process exit.
    std::uint64_t next_placement_generation = 1;
    std::shared_ptr<PlacementSession> placement_session;

    [[nodiscard]] net::Endpoint endpoint() const { return {config.host, config.port}; }

    void invalidate_placement() {
        if (!placement_session) {
            return;
        }
        placement_session->stopped = true;
        // Both slots belong to this generation only. Never emit again from
        // the destructor after a completed stop or cancel a newer process.
        placement_session->monitor_cancel.emit(boost::asio::cancellation_type::all);
        placement_session->output_cancel.emit(boost::asio::cancellation_type::all);
        placement_session.reset();
    }

    boost::asio::awaitable<void> drain_output(std::shared_ptr<PlacementSession> session, int fd) {
        boost::asio::posix::stream_descriptor output{loop.ioc(), fd};
        std::array<char, 4096> buffer{};
        while (!session->stopped) {
            boost::system::error_code ec;
            const auto read = co_await output.async_read_some(
                boost::asio::buffer(buffer),
                boost::asio::bind_cancellation_slot(session->output_cancel.slot(),
                                                    boost::asio::redirect_error(boost::asio::use_awaitable, ec)));
            session->output_cancel.slot().clear();
            if (ec || read == 0 || session->stopped) {
                if (!session->stopped && (ec == boost::asio::error::eof || read == 0)) {
                    session->parser.finish();
                }
                break;
            }
            session->parser.feed(std::string_view{buffer.data(), read});
        }
    }

    void on_process_exit(process::ExitStatus status) {
        if (expected_stop.load()) {
            return;
        }
        invalidate_placement();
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

        const auto exit_code = status.kind == process::ExitStatus::Kind::Exited ? status.value : -status.value;
        const auto pid = child.has_value() ? static_cast<std::int64_t>(child->pid()) : std::int64_t{0};
        loop.post(ProcessExited{
            .pid = pid,
            .exit_code = exit_code,
            .deployment_id = config.deployment_id,
            .error_code = to_error_code(*last_error),
        });
    }

    boost::asio::awaitable<void> monitor_process(std::shared_ptr<PlacementSession> session) {
        if (session->stopped || !child.has_value() || child->pidfd() < 0) {
            co_return;
        }

        boost::asio::posix::stream_descriptor sd{loop.ioc(), child->pidfd()};

        while (true) {
            const auto current = state.load();
            if (current != types::RpcState::Starting && current != types::RpcState::Running) {
                sd.release();
                co_return;
            }

            boost::system::error_code ec;
            co_await sd.async_wait(
                boost::asio::posix::stream_descriptor::wait_read,
                boost::asio::bind_cancellation_slot(session->monitor_cancel.slot(),
                                                    boost::asio::redirect_error(boost::asio::use_awaitable, ec)));
            session->monitor_cancel.slot().clear();
            if (ec || session->stopped) {
                sd.release();
                co_return;
            }

            siginfo_t info{};
            const int rv = TEMP_FAILURE_RETRY(
                waitid(kPidfdIdType, static_cast<id_t>(child->pidfd()), &info, WEXITED | WNOHANG | WNOWAIT));

            if (rv < 0) {
                sd.release();
                co_return;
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
        }
    }

    // The socket EOF handler may run before the pidfd monitor coroutine gets
    // scheduled, so on a stream error the monitor may not have set Failed yet.
    // Check the child synchronously. WNOWAIT keeps the zombie for
    // ChildProcess::wait(); on_process_exit() ignores repeat classifications.
    void detect_process_exit() {
        if (expected_stop.load() || !child.has_value() || child->pidfd() < 0) {
            return;
        }
        const auto current = state.load();
        if (current != types::RpcState::Starting && current != types::RpcState::Running) {
            return;
        }
        siginfo_t info{};
        if (TEMP_FAILURE_RETRY(
                waitid(kPidfdIdType, static_cast<id_t>(child->pidfd()), &info, WEXITED | WNOHANG | WNOWAIT)) != 0 ||
            info.si_pid == 0) {
            return;
        }
        process::ExitStatus st;
        st.kind = info.si_code == CLD_EXITED ? process::ExitStatus::Kind::Exited : process::ExitStatus::Kind::Signaled;
        st.value = info.si_status;
        on_process_exit(st);
    }

    // Returns the error to emit when a stream ends without a terminal event.
    // Prefers monitor's classification (state == Failed), then peeks at kernel
    // state (race-safe against TCP FIN / pidfd wake ordering), falls back to
    // the stream error.
    [[nodiscard]] EngineError classify_stream_error(EngineError fallback) const {
        if (state.load() == types::RpcState::Failed && last_error.has_value()) {
            return *last_error;
        }
        if (child.has_value()) {
            if (const auto err = peek_process_death(*child); err.has_value()) {
                return *err;
            }
        }
        return fallback;
    }
};

Engine::Engine(EventLoop& loop, std::filesystem::path executable)
    : impl_(std::make_shared<Impl>(loop, std::move(executable))) {}

Engine::~Engine() {
    if (impl_) {
        impl_->invalidate_placement();
        if (impl_->child.has_value()) {
            impl_->child->stop();
        }
    }
}

tl::expected<void, EngineError> Engine::start(const LaunchConfig& config) {
    const auto current = impl_->state.load();
    if (current == types::RpcState::Starting || current == types::RpcState::Loading ||
        current == types::RpcState::Running) {
        return tl::unexpected{EngineError::AlreadyRunning};
    }

    impl_->invalidate_placement();

    // RDMA is force-disabled on both ends: build flag + runtime env.
    // Safe: all Engine methods run on the single io thread.
    impl_->spawn_error.clear();
    if (::setenv("GGML_RPC_NO_RDMA", "1", 1) != 0) {
        impl_->spawn_error = std::system_error(errno, std::generic_category(), "GGML_RPC_NO_RDMA").what();
        return tl::unexpected{EngineError::SpawnFailed};
    }

    impl_->config = config;
    try {
        impl_->child = process::ChildProcess::spawn(process::Role::Engine, impl_->executable.string(),
                                                    flags_for_spawn(config, impl_->executable));
    } catch (const std::system_error& error) {
        impl_->spawn_error = error.what();
        return tl::unexpected{EngineError::SpawnFailed};
    }

    impl_->state.store(types::RpcState::Starting);
    impl_->expected_stop.store(false);
    impl_->last_error.reset();

    auto session = std::make_shared<Impl::PlacementSession>();
    session->generation = impl_->next_placement_generation++;
    session->deployment_id = config.deployment_id;
    session->diagnostics_enabled = config.placement_diagnostics;
    session->parser.reset(config.placement_diagnostics ? config.expected_layers : 0, config.deployment_id);
    impl_->placement_session = session;

    // Always drain stdout/stderr: even without placement diagnostics an
    // undrained pipe blocks llama-server once its buffer fills.
    const int output_fd = impl_->child->release_output_fd();
    if (output_fd >= 0) {
        boost::asio::co_spawn(
            impl_->loop.ioc(),
            [impl = impl_, session, output_fd]() -> boost::asio::awaitable<void> {
                try {
                    co_await impl->drain_output(session, output_fd);
                    // NOLINTNEXTLINE(bugprone-empty-catch): output draining must never crash the io loop.
                } catch (...) {
                    // Cancellation during process teardown is expected.
                }
            },
            boost::asio::detached);
    }

    boost::asio::co_spawn(
        impl_->loop.ioc(),
        [impl = impl_, session]() -> boost::asio::awaitable<void> { co_await impl->monitor_process(session); },
        boost::asio::detached);

    return {};
}

boost::asio::awaitable<tl::expected<void, EngineError>> Engine::wait_ready(milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;

    while (true) {
        const auto now = std::chrono::steady_clock::now();

        if (now >= deadline) {
            break;
        }

        if (impl_->state.load() == types::RpcState::Failed) {
            co_return tl::unexpected{impl_->last_error.value_or(EngineError::ProcessCrashed)};
        }

        const auto remaining = std::chrono::duration_cast<milliseconds>(deadline - now);

        if (remaining <= milliseconds{0}) {
            break;
        }

        net::Request request;
        request.method = net::HttpMethod::Get;
        request.path = "/health";

        // Каждый HTTP-запрос ограничен остатком общего deadline.
        net::RequestOptions options;
        options.response_timeout = remaining;

        try {
            const auto response = co_await impl_->http_client.request(impl_->endpoint(), request, options);

            if (response.status == 200) {
                impl_->state.store(types::RpcState::Running);

                co_return tl::expected<void, EngineError>{};
            }
        } catch (const std::system_error&) {
            if (impl_->state.load() == types::RpcState::Failed) {
                co_return tl::unexpected{impl_->last_error.value_or(EngineError::ProcessCrashed)};
            }

            // Ошибка подключения или таймаут отдельного запроса
            // не обязательно означает смерть процесса.
            // Продолжаем попытки до общего deadline.
        }

        const auto after_request = std::chrono::steady_clock::now();

        if (after_request >= deadline) {
            break;
        }

        const auto next_remaining = std::chrono::duration_cast<milliseconds>(deadline - after_request);

        if (next_remaining <= milliseconds{0}) {
            break;
        }

        boost::asio::steady_timer timer{impl_->loop.ioc()};

        timer.expires_after(std::min(kHealthPollInterval, next_remaining));

        boost::system::error_code error;

        co_await timer.async_wait(boost::asio::redirect_error(boost::asio::use_awaitable, error));

        if (error) {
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

    impl_->invalidate_placement();

    if (!impl_->child.has_value()) {
        co_return;
    }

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
        static_cast<void>(impl_->child->wait());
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
    st.spawn_error = impl_->spawn_error;
    return st;
}

std::optional<EnginePlacementObservation> Engine::placement_observation() const {
    const auto& session = impl_->placement_session;
    if (!session || session->stopped || !session->diagnostics_enabled) {
        return std::nullopt;
    }

    EnginePlacementObservation observation;
    observation.deployment_id = session->deployment_id;
    observation.expected_layers = session->parser.expected_layers();
    observation.complete = session->parser.complete();
    observation.parse_error = session->parser.parse_error();
    observation.layer_to_device = session->parser.layer_to_device();
    observation.device_endpoints = session->parser.device_endpoints();
    observation.output_layer_device = session->parser.output_layer_device();
    observation.layers.reserve(observation.layer_to_device.size());
    observation.layer_devices.reserve(observation.layer_to_device.size());
    for (const auto& [layer, device] : observation.layer_to_device) {
        observation.layers.push_back(layer);
        observation.layer_devices.push_back(device);
    }
    return observation;
}

PlacementDiagnosticsState Engine::placement_diagnostics_state() const {
    const auto& session = impl_->placement_session;
    if (session && !session->stopped && session->diagnostics_enabled) {
        if (session->parser.parse_error()) {
            return PlacementDiagnosticsState::Failed;
        }
        if (session->parser.complete()) {
            return PlacementDiagnosticsState::Ready;
        }
        return PlacementDiagnosticsState::Pending;
    }
    return PlacementDiagnosticsState::Failed;
}

std::optional<std::string> Engine::placement_failure_reason() const {
    if (placement_diagnostics_state() != PlacementDiagnosticsState::Failed) {
        return std::nullopt;
    }
    if (impl_->placement_session && impl_->placement_session->diagnostics_enabled &&
        impl_->placement_session->parser.parse_error()) {
        return "placement_parse_error";
    }
    if (!impl_->config.placement_diagnostics) {
        return "placement_diagnostics_disabled";
    }
    return "placement_diagnostics_not_active";
}

boost::asio::awaitable<tl::expected<ProbeResult, EngineError>> Engine::probe() {
    const auto st = impl_->state.load();
    if (st == types::RpcState::Failed && impl_->last_error.has_value()) {
        co_return tl::unexpected{*impl_->last_error};
    }
    if (st != types::RpcState::Running) {
        co_return tl::unexpected{EngineError::ConnectionFailed};
    }

    const auto endpoint = impl_->endpoint();
    net::Request req;
    req.method = net::HttpMethod::Post;
    req.path = "/completion";
    req.headers.set("Content-Type", "application/json");
    req.body =
        nlohmann::json{
            {"prompt", "hello"},
            {"stream", true},
            {"n_predict", 1},
            {"temperature", 0},
        }
            .dump();

    try {
        net::RequestOptions opts;
        opts.response_timeout = std::chrono::seconds{30};
        auto stream = co_await impl_->http_client.stream(endpoint, req, opts);
        CompletionStream parser;

        const auto head_status = static_cast<int>(stream.head().status);
        if (head_status != 200) {
            stream.close();
            if (head_status >= 500) {
                co_return tl::unexpected{EngineError::HttpServerError};
            }
            co_return tl::unexpected{EngineError::HttpClientError};
        }

        while (true) {
            const auto chunk = co_await stream.read_chunk();
            if (!chunk.has_value()) {
                break;
            }
            if (auto feed_result = parser.feed(*chunk); !feed_result) {
                stream.close();
                co_return tl::unexpected{feed_result.error()};
            }
            while (true) {
                const auto next = parser.next();
                if (std::get_if<NoEvent>(&next)) {
                    break;
                }
                if (const auto* err = std::get_if<EngineError>(&next)) {
                    stream.close();
                    co_return tl::unexpected{*err};
                }
                if (std::get_if<ErrorInfo>(&next)) {
                    stream.close();
                    co_return tl::unexpected{EngineError::HttpClientError};
                }
                if (std::get_if<TokenText>(&next)) {
                    continue;
                }
                if (const auto* done = std::get_if<DoneInfo>(&next)) {
                    stream.close();
                    ProbeResult result;
                    result.tok_s = done->predicted_tok_s;
                    result.output_tokens = done->output_tokens;
                    result.timings = done->timings;
                    co_return result;
                }
            }
        }

        co_return tl::unexpected{EngineError::MalformedResponse};
    } catch (const std::system_error&) {
        co_return tl::unexpected{EngineError::ConnectionFailed};
    }
}

std::unique_ptr<dispatcher::GenerationHandle> Engine::start_generation(const dispatcher::GenerationRequest& request,
                                                                       dispatcher::GenerationCallbacks callbacks) {
    if (impl_->state.load() != types::RpcState::Running) {
        return nullptr;
    }

    auto state = std::make_shared<GenerationState>();
    auto impl = impl_;
    const auto endpoint = impl->endpoint();
    const auto deployment_id = impl->config.deployment_id;
    const auto messages = request.payload;
    const auto epoch = impl->next_epoch.fetch_add(1);

    boost::asio::co_spawn(
        impl_->loop.ioc(),
        [impl, state, endpoint, deployment_id, messages, request_id = request.request_id, epoch,
         callbacks = std::move(callbacks)]() mutable -> boost::asio::awaitable<void> {
            GenerationContext ctx{
                .state = state,
                .callbacks = std::move(callbacks),
                .generation_epoch = epoch,
            };

            try {
                const auto prepared =
                    co_await prepare_prompt(impl->http_client, endpoint, *messages, state->signal.slot());
                if (state->cancelled.load()) {
                    ctx.emit_done_stopped();
                    co_return;
                }
                if (!prepared) {
                    ctx.emit_error(prepared.error());
                    co_return;
                }

                if (prepared->input_tokens >= types::kContextLimit) {
                    ctx.emit_error(EngineError::ContextExceeded, prepared->input_tokens, types::kContextLimit);
                    co_return;
                }

                const auto remaining = types::kContextLimit - prepared->input_tokens;
                types::ContextTokens effective_max = remaining;
                if (const auto it = messages->find("max_new_tokens");
                    it != messages->end() && it->is_number_integer()) {
                    // is_number_integer() is true for both signed and unsigned. nlohmann::json
                    // parses wire values as unsigned but in-process JSON from an int may be
                    // signed.
                    std::uint64_t v = 0;
                    if (it->is_number_unsigned()) {
                        v = it->get<std::uint64_t>();
                    } else {
                        const auto s = it->get<std::int64_t>();
                        if (s > 0) {
                            v = static_cast<std::uint64_t>(s);
                        }
                    }
                    if (v > 0) {
                        effective_max = static_cast<types::ContextTokens>(std::min<std::uint64_t>(v, remaining));
                    }
                }

                if (state->cancelled.load()) {
                    ctx.emit_done_stopped();
                    co_return;
                }
                if (ctx.callbacks.on_started) {
                    ctx.callbacks.on_started(dispatcher::EngineStartedInfo{
                        .request_id = request_id,
                        .input_tokens = prepared->input_tokens,
                        .deployment_id = deployment_id,
                        .generation_epoch = epoch,
                    });
                }

                const CompletionBudget budget{.remaining_context = remaining, .max_tokens = effective_max};
                const auto stream_result = co_await stream_generation(impl->http_client, endpoint, prepared->prompt,
                                                                      budget, state->signal.slot(), ctx);

                if (state->cancelled.load()) {
                    ctx.emit_done_stopped();
                    co_return;
                }
                if (!stream_result) {
                    ctx.emit_error(impl->classify_stream_error(stream_result.error()));
                }
            } catch (const std::system_error& e) {
                if (e.code() == net::make_error_code(net::NetErrc::cancelled) || state->cancelled.load()) {
                    ctx.emit_done_stopped();
                    co_return;
                }
                ctx.emit_error(impl->classify_stream_error(EngineError::ConnectionFailed));
            } catch (...) {
                if (state->cancelled.load()) {
                    ctx.emit_done_stopped();
                } else {
                    ctx.emit_error(EngineError::MalformedResponse);
                }
            }
        },
        boost::asio::detached);

    return std::make_unique<EngineGenerationHandle>(std::move(state));
}

// Code is ignored when estimate has value (convention: value = success)!!!
// Passing ProtocolError is semantically wrong but the interface requires a code.
void Engine::estimate_context(const nlohmann::json& messages, dispatcher::EngineGateway::EstimateCallback callback) {
    if (impl_->state.load() != types::RpcState::Running) {
        callback(std::nullopt, types::ErrorCode::ModelNotStarted);
        return;
    }

    auto impl = impl_;
    const auto endpoint = impl->endpoint();

    boost::asio::co_spawn(
        impl_->loop.ioc(),
        [impl, endpoint, messages, callback = std::move(callback)]() -> boost::asio::awaitable<void> {
            try {
                const auto prepared = co_await prepare_prompt(impl->http_client, endpoint, messages, {});
                if (!prepared) {
                    const auto code = (prepared.error() == EngineError::HttpServerError)
                                          ? types::ErrorCode::EngineCrashed
                                          : types::ErrorCode::ProtocolError;
                    callback(std::nullopt, code);
                    co_return;
                }

                const auto tokens = prepared->input_tokens;
                dispatcher::ContextEstimate estimate;
                estimate.tokens = tokens;
                estimate.limit = types::kContextLimit;
                estimate.pct = types::kContextLimit > 0
                                   ? static_cast<double>(tokens) / static_cast<double>(types::kContextLimit) * 100.0
                                   : 0.0;
                // Code is ignored when estimate has value (convention: value = success).
                // Passing ProtocolError is semantically wrong but the interface requires a code.
                callback(estimate, types::ErrorCode::ProtocolError);
            } catch (const std::system_error&) {
                callback(std::nullopt, types::ErrorCode::EngineCrashed);
            } catch (...) {
                callback(std::nullopt, types::ErrorCode::ProtocolError);
            }
        },
        boost::asio::detached);
}

}  // namespace swarm::initiator::engine
