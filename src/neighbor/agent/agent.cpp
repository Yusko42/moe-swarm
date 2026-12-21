#include "agent.hpp"

#include <algorithm>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/ip/address_v4.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/redirect_error.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/beast/core/tcp_stream.hpp>
#include <chrono>
#include <cmath>
#include <exception>
#include <limits>
#include <map>
#include <stdexcept>
#include <system_error>
#include <utility>

#include "auth/sha256.hpp"
#include "log/logger.hpp"
#include "net/error.hpp"
#include "net/http_client.hpp"
#include "net/http_types.hpp"
#include "process/cgroup.hpp"
#include "protocol.hpp"
#include "rpc_process.hpp"

namespace swarm::agent {
namespace {
namespace asio = boost::asio;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
using Json = nlohmann::json;
constexpr auto kForcedLeaveWait = 500ms;

net::ClientConfig client_config() {
    net::ClientConfig config;
    // До шести пульсов могут ждать ответа при тайм-аутах 1 + 5 секунд.
    config.max_connections_per_endpoint = 8;
    return config;
}

bool hex_digest(const std::string& value) {
    return value.size() == 64 && std::ranges::all_of(value, [](unsigned char ch) {
               return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
           });
}

types::ErrorCode registration_error(const net::Response& response) {
    const auto body = Json::parse(response.body, nullptr, false);
    if (body.is_object()) {
        const auto error = body.find("error");
        if (error != body.end() && error->is_object()) {
            const auto code = error->find("code");
            if (code != error->end() && code->is_string()) {
                const auto parsed = types::parse_error_code(code->get_ref<const std::string&>());
                if (parsed) return *parsed;
            }
        }
    }
    return response.status == 401 || response.status == 403 || response.status == 404 ? types::ErrorCode::AuthFailed
                                                                                      : types::ErrorCode::ProtocolError;
}

void validate_cpu_backends(const AgentConfig& config) {
    if (!config.cpu_backend_directory.is_absolute() || config.cpu_backend_sha256.empty()) {
        throw std::invalid_argument("Нужны каталог CPU-библиотек и эталонные SHA-256 сборки");
    }
    std::size_t verified = 0;
    for (const auto& file : std::filesystem::directory_iterator(config.cpu_backend_directory)) {
        const auto name = file.path().filename().string();
        if (!name.starts_with("libggml-cpu-") || !name.ends_with(".so")) continue;
        const auto expected = config.cpu_backend_sha256.find(name);
        if (expected == config.cpu_backend_sha256.end() || !file.is_regular_file() || !hex_digest(expected->second) ||
            auth::sha256_hex(auth::sha256_file(file.path())) != expected->second) {
            throw std::invalid_argument("CPU-библиотека не соответствует эталонной сборке: " + name);
        }
        ++verified;
    }
    if (verified != config.cpu_backend_sha256.size()) {
        throw std::invalid_argument("Не найдены все CPU-библиотеки эталонной сборки");
    }
}

void validate(const AgentConfig& config, const AgentCallbacks& callbacks) {
    if (!net::parse_endpoint(net::to_string(config.initiator)) || !net::is_valid_port(config.initiator.port) ||
        !net::parse_endpoint(net::to_string(config.rpc_listen)) || !net::is_valid_port(config.rpc_listen.port) ||
        config.rpc_listen.host == "0.0.0.0" || !config.rpc_executable.is_absolute() ||
        !config.rpc_output.is_absolute() || !config.log_file.is_absolute() ||
        config.log_file.lexically_normal() == config.rpc_output.lexically_normal() ||
        (!config.rpc_launcher.empty() && !config.rpc_launcher.is_absolute())) {
        throw std::invalid_argument("Нужны IPv4-адреса, порты и абсолютные пути RPC и его журнала");
    }
    const auto& r = config.registration;
    if (!hex_digest(r.node_hw_id) || !hex_digest(r.binary_sha256) || r.hostname.empty() || r.engine_commit.empty() ||
        r.ggml_rpc_version == 0 || r.cores == 0 || r.mem_bw_Bps == 0 || r.ram_bytes == 0 ||
        r.mem_available_bytes < r.ram_bytes || !callbacks.measure || !callbacks.on_exit) {
        throw std::invalid_argument("Неполные данные регистрации или callbacks агента");
    }
    if (auth::sha256_hex(auth::sha256_file(config.rpc_executable)) != r.binary_sha256) {
        throw std::invalid_argument("SHA-256 файла RPC не совпадает с данными регистрации");
    }
    validate_cpu_backends(config);
}

bool same_key(const detail::Desired& left, const detail::Desired& right) {
    return left.deployment_id == right.deployment_id && left.action == right.action;
}

void check_measurements(const Measurements& value) {
    if (!std::isfinite(value.cpu_score) || value.cpu_score < 0 || (value.progress_pct && *value.progress_pct > 100)) {
        throw std::invalid_argument("Некорректные измерения агента");
    }
}
}  // namespace

class Agent::Session : public std::enable_shared_from_this<Session> {
   public:
    Session(asio::io_context& io, AgentConfig config, AgentCallbacks callbacks)
        : io_(io),
          config_(std::move(config)),
          callbacks_(std::move(callbacks)),
          client_(io, client_config()),
          heartbeat_timer_(io),
          monitor_timer_(io),
          probe_(io),
          group_(config_.cgroup_directory ? process::Cgroup(*config_.cgroup_directory) : process::Cgroup::current()) {
        validate(config_, callbacks_);
    }

    void start() {
        if (started_) return;
        started_ = true;
        asio::co_spawn(io_, monitor(), [self = shared_from_this()](const std::exception_ptr& failure) {
            if (failure) self->emergency_stop();
        });
        asio::co_spawn(io_, heartbeat(), [self = shared_from_this()](const std::exception_ptr& failure) {
            if (failure) {
                self->observed_.last_error = types::ErrorCode::ProtocolError;
                self->begin_exit(ExitReason::RegistrationFailed, true);
            }
        });
    }

    void stop(bool force = false) noexcept {
        try {
            begin_exit(ExitReason::Stopped, force);
        } catch (...) {
            emergency_stop();
        }
    }

    void request_leave(bool force) {
        if (finished_ || forced_leave_deadline_) return;
        if (exiting_) {
            if (*exiting_ == ExitReason::Left) rpc_.stop(true);
            return;
        }
        if (force || leave_requested_) {
            // Stop local work now, but let join/leave finish before begin_exit closes the client.
            forced_leave_deadline_ = Clock::now() + kForcedLeaveWait;
            measure_stop_.request_stop();
            action_deadline_.reset();
            rpc_.stop(true);
            if (rpc_.active()) observed_.rpc_state = types::RpcState::Stopping;
        }
        if (leave_requested_) return;
        leave_requested_ = true;
        observed_.node_state = types::NodeState::Leaving;
        start_leave();
        notify();
    }

    void update_measurements(Measurements value) {
        check_measurements(value);
        if (finished_) return;
        if (observed_.measurements.progress_pct == 100)
            value.progress_pct = 100;
        else if (!value.progress_pct && observed_.loading_memory)
            value.progress_pct = observed_.measurements.progress_pct;
        else if (value.progress_pct)
            external_progress_ = true;
        // Passive transfer updates do not replace the completed CPU/memory sample.
        value.mem_bw_Bps = observed_.measurements.mem_bw_Bps;
        value.available_bytes = observed_.measurements.available_bytes;
        if (observed_.measurements.cpu_score > 0) value.cpu_score = observed_.measurements.cpu_score;
        observed_.measurements = value;
        if (value.progress_pct && rpc_.active() && !rpc_.stopping()) apply_progress(*value.progress_pct);
    }

    void begin_loading(types::DeploymentId id, LayerMemory layers) {
        if (!desired_ || desired_->action != types::Action::RpcRunning || id != observed_.deployment_id ||
            !rpc_.active() || rpc_.stopping() ||
            (observed_.rpc_state != types::RpcState::Running && observed_.rpc_state != types::RpcState::Loading)) {
            throw std::invalid_argument("Нет готового RPC для указанного развёртывания");
        }
        const auto capacity = static_cast<types::Bytes>(desired_->rpc_mem_mib) * 1024 * 1024;
        if (layers.weights_bytes == 0 || layers.weights_bytes > capacity ||
            layers.kv_bytes > capacity - layers.weights_bytes) {
            throw std::invalid_argument("Веса и KV не помещаются в назначенную память RPC");
        }
        if (observed_.loading_memory) {
            const auto prior = observed_.loading_memory->layers;
            if (prior.weights_bytes != layers.weights_bytes || prior.kv_bytes != layers.kv_bytes) {
                throw std::invalid_argument("План загрузки изменился без нового deployment_id");
            }
            return;
        }
        const auto metrics = group_.read_metrics();
        observed_.memory_current = metrics.memory_current;
        observed_.memory_peak = metrics.memory_peak;
        observed_.loading_memory = LoadingMemory{.layers = layers, .base_bytes = metrics.memory_current};
        observed_.measurements.bandwidth_Bps = 0;
        external_progress_ = false;
        action_deadline_ = Clock::now() + desired_->deadline;
        apply_progress(0);
    }

    [[nodiscard]] Observed observed() const { return observed_; }

   private:
    void apply_progress(unsigned int value) {
        if (observed_.measurements.progress_pct == 100) value = 100;
        const bool changed = observed_.measurements.progress_pct != value;
        observed_.measurements.progress_pct = value;
        loading_ = value < 100;
        if (observed_.loading_memory) {
            observed_.rpc_state = loading_ ? types::RpcState::Loading : types::RpcState::Running;
            if (!loading_) action_deadline_.reset();
        }
        if (changed) notify();
    }

    void refresh_loading() {
        // Завершённая загрузка не пересчитывается до смены deployment_id.
        if (!observed_.loading_memory || observed_.measurements.progress_pct == 100 || external_progress_ ||
            !rpc_.active() || rpc_.stopping())
            return;
        const auto& memory = *observed_.loading_memory;
        const auto loaded =
            observed_.memory_current > memory.base_bytes ? observed_.memory_current - memory.base_bytes : 0;
        const auto percent = std::min(100.0L, static_cast<long double>(loaded) * 100 / memory.layers.weights_bytes);
        apply_progress(static_cast<unsigned int>(percent));
    }

    void write_log(std::string name, std::optional<types::ErrorCode> code = std::nullopt) {
        log::LogEvent event{};
        event.event = std::move(name);
        event.deployment_id = observed_.deployment_id;
        event.code = code;
        event.bytes = observed_.memory_current;
        event.peak_bytes = observed_.memory_peak;
        event.rtt_us = observed_.rtt_us;
        event.bandwidth_Bps = observed_.measurements.bandwidth_Bps;
        logger_->write(event);
    }

    void log_observed() {
        if (!logger_ || logging_failed_) return;
        try {
            if (!logged_) write_log("agent_registered");
            if (!logged_ || logged_->deployment_id != observed_.deployment_id) write_log("deployment_changed");
            if (!logged_ || logged_->rpc_state != observed_.rpc_state)
                write_log("rpc_" + std::string(types::to_string(observed_.rpc_state)));
            if (!logged_ || logged_->node_state != observed_.node_state)
                write_log("agent_" + std::string(types::to_string(observed_.node_state)));
            if (observed_.last_error && (!logged_ || logged_->last_error != observed_.last_error))
                write_log("agent_error", observed_.last_error);
            logged_ = observed_;
        } catch (...) {
            // После ошибки записи экземпляр log нельзя использовать повторно.
            logging_failed_ = true;
            if (!observed_.last_error) observed_.last_error = types::ErrorCode::ProtocolError;
            begin_exit(ExitReason::Stopped, true);
        }
    }

    void notify() {
        log_observed();
        if (callbacks_.on_observed) {
            try {
                callbacks_.on_observed(observed_);
            } catch (...) {
                observed_.last_error = types::ErrorCode::ProtocolError;
            }
        }
    }

    void begin_exit(ExitReason reason, bool force) {
        if (finished_) return;
        if (!exiting_) {
            exiting_ = reason;
            measure_stop_.request_stop();
            action_deadline_.reset();
            client_.close_all();
            heartbeat_timer_.cancel();
            boost::system::error_code ignored;
            probe_.socket().close(ignored);
        }
        rpc_.stop(force);
        if (rpc_.active()) observed_.rpc_state = types::RpcState::Stopping;
        if (!started_) finish();
    }

    void finish() {
        if (finished_) return;
        finished_ = true;
        client_.close_all();
        heartbeat_timer_.cancel();
        monitor_timer_.cancel();
        observed_.rpc_state = types::RpcState::Stopped;
        observed_.node_state = exiting_ == ExitReason::InitiatorLost ? types::NodeState::Lost : types::NodeState::Left;
        notify();
        try {
            callbacks_.on_exit(exiting_.value_or(ExitReason::Stopped));
        } catch (...) {
            // Ошибка внешнего обработчика не должна оставлять дочерний процесс.
        }
    }

    void emergency_stop() noexcept {
        observed_.last_error = types::ErrorCode::EngineCrashed;
        exiting_ = ExitReason::Stopped;
        try {
            // Только аварийный путь: сначала собрать RPC, затем сообщить о завершении.
            rpc_.kill_and_wait();
            finish();
        } catch (...) {
            // ChildProcess остаётся последним рубежом очистки при ошибке системного вызова.
        }
    }

    asio::awaitable<Json> post(std::string path, Json body) {
        net::Request request;
        request.method = net::HttpMethod::Post;
        request.path = std::move(path);
        request.headers.set("Content-Type", "application/json");
        request.headers.set("X-Protocol-Version", "1");
        if (registered_) request.headers.set("Authorization", "Bearer " + token_);
        request.body = body.dump();
        net::RequestOptions options;
        options.service = net::ServiceClass::control;
        options.connect_timeout = 1s;
        const bool measuring = desired_ && desired_->action == types::Action::Measure && action_deadline_;
        const bool starting = desired_ && desired_->action == types::Action::RpcRunning &&
                              observed_.rpc_state != types::RpcState::Running;
        options.response_timeout = (loading_ || measuring || starting) ? 5s : 2s;
        const auto sent = Clock::now();
        const auto response = co_await client_.request(config_.initiator, request, options);
        if (response.status != 200 && response.status != 202) {
            if (!registered_) {
                observed_.last_error = registration_error(response);
                begin_exit(ExitReason::RegistrationFailed, true);
            } else if (response.status == 401 || response.status == 403 || response.status == 404) {
                observed_.last_error = types::ErrorCode::AuthFailed;
                begin_exit(ExitReason::InitiatorLost, true);
            }
            throw std::runtime_error("Инициатор отклонил запрос");
        }
        const auto us = std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - sent).count();
        observed_.rtt_us =
            static_cast<types::RttUs>(std::min<std::int64_t>(us, std::numeric_limits<types::RttUs>::max()));
        co_return Json::parse(response.body);
    }

    Json heartbeat_body() {
        if (observed_.seq == types::kMaxDeploymentId) throw std::overflow_error("Исчерпан seq агента");
        ++observed_.seq;
        return detail::heartbeat_body(observed_, config_, swarm_id_, node_id_);
    }

    void fence(types::DeploymentId id) {
        if (id != observed_.deployment_id && rpc_.active()) {
            rpc_.stop(true);
            observed_.rpc_state = types::RpcState::Stopping;
        }
        if (fenced_deployment_ && id < *fenced_deployment_) {
            throw std::invalid_argument("protocol_error: устаревший deployment_id");
        }
        if (!fenced_deployment_ || id > *fenced_deployment_) {
            fenced_deployment_ = id;
            if (desired_ && desired_->deployment_id != id) {
                // Старое назначение больше нельзя продолжать даже при ошибке в новом ответе.
                desired_.reset();
                measure_stop_.request_stop();
                action_deadline_.reset();
                attempted_.clear();
                observed_.loading_memory.reset();
                external_progress_ = false;
            }
        }
    }

    void accept(const detail::Reply& reply) {
        const auto& next = reply.desired;
        if (reply.session) {
            observed_.session = reply.session;
            logger_ = std::make_unique<log::SwarmLogger>(
                config_.log_file, log::LogContext{reply.session->swarm_id, reply.session->node_id});
        }
        if (reply.server_ts_mono_ns) observed_.server_ts_mono_ns = reply.server_ts_mono_ns;
        fence(next.deployment_id);
        heartbeat_period_ = reply.heartbeat;
        if (desired_ && same_key(next, *desired_) && next != *desired_) {
            throw std::invalid_argument("protocol_error: параметры повторного назначения изменились");
        }
        const bool same_deployment = desired_ && next.deployment_id == desired_->deployment_id;
        if (same_deployment) {
            const auto prior = attempted_.find(next.action);
            if (prior != attempted_.end() && next != prior->second) {
                throw std::invalid_argument("protocol_error: изменено уже выполненное назначение");
            }
        } else {
            attempted_.clear();
            observed_.measurements = {};
        }
        // noop не отменяет выполняющийся замер и не останавливает RPC того же развёртывания.
        const bool noop = same_deployment && next.action == types::Action::Noop;
        if ((!desired_ || !same_key(next, *desired_)) && !noop) {
            measure_stop_.request_stop();
            measure_stop_ = std::stop_source{};
            action_deadline_.reset();
            observed_.last_error.reset();
        }
        if (!noop)
            desired_ = next;
        else
            attempted_.insert_or_assign(next.action, next);
        if (!leave_requested_) {
            // A reply may describe the state before the local benchmark completed.
            if (desired_ && desired_->action == types::Action::Measure && attempted_.contains(types::Action::Measure)) {
                observed_.node_state = action_deadline_ ? types::NodeState::Measuring : types::NodeState::Idle;
            } else {
                observed_.node_state = reply.node_state;
            }
        }
        if (next.action == types::Action::Disband) begin_exit(ExitReason::Disbanded, false);
        if (next.action == types::Action::LeaveAllowed) begin_exit(ExitReason::Left, false);
        if (!rpc_.active() || (!observed_.measurements.progress_pct && reply.node_state == types::NodeState::Assigned))
            loading_ = false;
        else if (observed_.measurements.progress_pct)
            loading_ = *observed_.measurements.progress_pct < 100;
        last_response_ = Clock::now();
        notify();
    }

    asio::awaitable<void> heartbeat() {
        if (exiting_ || finished_) co_return;
        try {
            const auto body = co_await post("/agent/v1/join", detail::registration_body(config_));
            if (exiting_) co_return;
            const auto reply = detail::parse_reply(body, true);
            swarm_id_ = reply.swarm_id;
            node_id_ = reply.node_id;
            token_ = reply.token;
            registered_ = true;
            // Join has its own HTTP timeout. Only now can a forced leave use the session token.
            if (forced_leave_deadline_) forced_leave_deadline_ = Clock::now() + kForcedLeaveWait;
            accept(reply);
            // The console can receive both /leave lines before we have the session token.
            if (leave_requested_) start_leave();
        } catch (const std::system_error& error) {
            // Сетевой сбой до получения ответа отличается от отказа Инициатора.
            const auto code = error.code();
            if (registered_ || (code.category() == net::net_category() && code != net::NetErrc::timeout &&
                                code != net::NetErrc::closed && code != net::NetErrc::connect_failed)) {
                observed_.last_error = types::ErrorCode::ProtocolError;
            }
            begin_exit(ExitReason::RegistrationFailed, true);
            co_return;
        } catch (const std::exception&) {
            if (!observed_.last_error) observed_.last_error = types::ErrorCode::ProtocolError;
            begin_exit(ExitReason::RegistrationFailed, true);
            co_return;
        }
        auto next = Clock::now();
        while (!exiting_ && !finished_) {
            heartbeat_timer_.expires_at(next);
            boost::system::error_code error;
            co_await heartbeat_timer_.async_wait(asio::redirect_error(asio::use_awaitable, error));
            if (error || exiting_ || finished_ || forced_leave_deadline_) co_return;
            if (leave_requested_) start_leave();  // Retry a failed graceful request on the next pulse.
            // Таймер пульса не ждёт завершения предыдущих HTTP-запросов.
            if (pending_pulses_ < 7) {
                ++pending_pulses_;
                asio::co_spawn(io_, pulse(), [self = shared_from_this()](const std::exception_ptr& failure) {
                    --self->pending_pulses_;
                    if (failure && !self->exiting_ && !self->finished_) self->emergency_stop();
                });
            }
            next += heartbeat_period_;
            if (next <= Clock::now()) next = Clock::now() + heartbeat_period_;
        }
    }

    void start_leave() {
        if (!registered_ || exiting_ || finished_ || leave_sent_ || leave_pending_) return;
        leave_pending_ = true;
        asio::co_spawn(io_, send_leave(),
                       [self = shared_from_this()](const std::exception_ptr&) { self->leave_pending_ = false; });
    }

    asio::awaitable<void> send_leave() {
        try {
            static_cast<void>(co_await post("/agent/v1/leave", {{"swarm_id", swarm_id_}, {"node_id", node_id_}}));
            leave_sent_ = true;
        } catch (const std::exception&) {
            if (!exiting_ && !finished_) observed_.last_error = types::ErrorCode::ProtocolError;
        }
    }

    asio::awaitable<void> pulse() {
        if (exiting_ || finished_) co_return;
        auto body = heartbeat_body();
        const auto sequence = observed_.seq;
        try {
            const auto response = co_await post("/agent/v1/heartbeat", std::move(body));
            if (exiting_ || finished_ || forced_leave_deadline_ || sequence <= last_reply_seq_) co_return;
            last_reply_seq_ = sequence;
            // Проверка версии предшествует разбору параметров нового назначения.
            fence(detail::reply_deployment_id(response));
            accept(detail::parse_reply(response, false));
        } catch (const std::exception&) {
            if (!exiting_ && !finished_ && sequence >= last_reply_seq_ && !observed_.last_error) {
                observed_.last_error = types::ErrorCode::ProtocolError;
            }
        }
    }

    void start_measure(const detail::Desired& desired) {
        attempted_.insert_or_assign(desired.action, desired);
        action_deadline_ = Clock::now() + 10s;  // Бюджет фазы measure в архитектуре v0.6, §5.
        observed_.node_state = types::NodeState::Measuring;
        const auto token = measure_stop_.get_token();
        asio::co_spawn(
            io_, callbacks_.measure(token),
            [self = shared_from_this(), desired, token](const std::exception_ptr& failure, Measurements value) {
                if (self->finished_ || self->exiting_ || token.stop_requested() || !self->desired_ ||
                    !same_key(desired, *self->desired_))
                    return;
                self->action_deadline_.reset();
                if (!self->leave_requested_) self->observed_.node_state = types::NodeState::Idle;
                if (failure)
                    self->observed_.last_error = types::ErrorCode::NodeIncompatible;
                else {
                    try {
                        check_measurements(value);
                        if (value.cpu_score <= 0 || !value.available_bytes || !value.mem_bw_Bps ||
                            value.mem_bw_Bps > INT64_MAX) {
                            throw std::invalid_argument("Неполный замер CPU или памяти");
                        }
                        auto& measured = self->observed_.measurements;
                        measured.cpu_score = value.cpu_score;
                        measured.available_bytes = value.available_bytes;
                        measured.mem_bw_Bps = value.mem_bw_Bps;
                    } catch (const std::exception&) {
                        self->observed_.last_error = types::ErrorCode::ProtocolError;
                    }
                }
                self->notify();
            });
    }

    void reconcile() {
        if (!desired_ || exiting_ || finished_ || rpc_.stopping()) return;
        const auto desired = *desired_;
        if (attempted_.contains(desired.action)) return;
        if (rpc_.active()) {
            // Новый action также не должен запускать второй RPC поверх первого.
            rpc_.stop(false);
            observed_.rpc_state = types::RpcState::Stopping;
            notify();
            return;
        }
        observed_.deployment_id = desired.deployment_id;
        if (desired.action == types::Action::Measure) {
            start_measure(desired);
            return;
        }
        attempted_.insert_or_assign(desired.action, desired);
        if (desired.action != types::Action::RpcRunning) {
            observed_.rpc_state = types::RpcState::Stopped;
            return;
        }
        const auto limit = config_.registration.ram_bytes;
        // Лимит общей cgroup задан --memory до запуска агента и не меняется при размещении.
        if (desired.mem_limit_bytes != limit) {
            observed_.last_error = types::ErrorCode::ProtocolError;
            notify();
            return;
        }
        if (desired.threads > config_.registration.cores) {
            observed_.last_error = types::ErrorCode::NodeIncompatible;
            notify();
            return;
        }
        if (static_cast<std::uint64_t>(desired.rpc_mem_mib) * 1024 * 1024 > desired.mem_limit_bytes) {
            observed_.last_error = types::ErrorCode::InsufficientMemory;
            notify();
            return;
        }
        const auto port_error = net::probe_listen_port(config_.rpc_listen);
        if (port_error) {
            observed_.last_error = types::ErrorCode::ProtocolError;
            notify();
            return;
        }
        try {
            // Each deployment gets a fresh memory peak window. The cgroup
            // descriptor is retained so subsequent reads track this attempt.
            group_.reset_memory_peak();
            const auto metrics = group_.read_metrics();
            oom_kills_ = metrics.memory_events.at("oom_kill");
            observed_.memory_peak = metrics.memory_peak;
            rpc_oom_ = false;
            rpc_.start(config_, desired);
            loading_ = true;
            observed_.rpc_state = types::RpcState::Starting;
            action_deadline_ = Clock::now() + std::min(desired.deadline, std::chrono::milliseconds(15s));
        } catch (const std::exception&) {
            observed_.rpc_state = types::RpcState::Failed;
            observed_.last_error = types::ErrorCode::EngineCrashed;
        }
        notify();
    }

    asio::awaitable<void> probe_rpc() {
        const auto generation = observed_.deployment_id;
        probe_.expires_after(100ms);
        boost::system::error_code error;
        co_await probe_.async_connect(
            asio::ip::tcp::endpoint(asio::ip::make_address_v4(config_.rpc_listen.host), config_.rpc_listen.port),
            asio::redirect_error(asio::use_awaitable, error));
        boost::system::error_code ignored;
        probe_.socket().close(ignored);
        if (!error && !exiting_ && rpc_.active() && !rpc_.stopping() && generation == observed_.deployment_id) {
            observed_.rpc_state = types::RpcState::Running;
            action_deadline_.reset();
            notify();
        }
    }

    asio::awaitable<void> final_heartbeat() {
        // Подтверждать новый id можно после завершения RPC предыдущего развёртывания.
        if (desired_ &&
            (desired_->action == types::Action::Disband || desired_->action == types::Action::LeaveAllowed)) {
            observed_.deployment_id = desired_->deployment_id;
        }
        if (registered_ && exiting_ != ExitReason::InitiatorLost && exiting_ != ExitReason::RegistrationFailed) {
            net::ClientConfig config;
            config.connect_timeout = 250ms;
            config.response_timeout = 500ms;
            net::HttpClient final_client(io_, config);
            net::Request request;
            request.method = net::HttpMethod::Post;
            request.path = "/agent/v1/heartbeat";
            request.headers.set("Content-Type", "application/json");
            request.headers.set("X-Protocol-Version", "1");
            request.headers.set("Authorization", "Bearer " + token_);
            try {
                request.body = heartbeat_body().dump();
                static_cast<void>(co_await final_client.request(config_.initiator, request));
            } catch (const std::exception&) {
                // Потеря подтверждения не должна препятствовать локальному выходу.
            }
            final_client.close_all();
        }
        finish();
    }

    asio::awaitable<void> monitor() {
        while (!finished_) {
            const auto now = Clock::now();
            if (now >= next_memory_read_) {
                try {
                    const auto metrics = group_.read_metrics();
                    if (!metrics.limits.memory_max || *metrics.limits.memory_max > config_.registration.ram_bytes ||
                        !metrics.limits.swap_max || *metrics.limits.swap_max != 0 || metrics.limits.oom_group) {
                        throw std::runtime_error("Лимит cgroup узла не применён");
                    }
                    if (metrics.memory_current > observed_.memory_current) last_growth_ = now;
                    observed_.memory_current = metrics.memory_current;
                    observed_.memory_peak = metrics.memory_peak;
                    if (memory_initialized_ && metrics.memory_events.at("oom_kill") > oom_kills_) {
                        rpc_oom_ = true;
                        observed_.last_error = types::ErrorCode::EngineOom;
                    }
                    oom_kills_ = metrics.memory_events.at("oom_kill");
                    memory_initialized_ = true;
                    refresh_loading();
                } catch (const std::exception&) {
                    observed_.last_error = types::ErrorCode::CgroupUnavailable;
                    begin_exit(ExitReason::Stopped, true);
                }
                next_memory_read_ = now + 250ms;
            }
            const bool stopping = rpc_.stopping();
            if (rpc_.poll_exit()) {
                observed_.rpc_state = stopping ? types::RpcState::Stopped : types::RpcState::Failed;
                loading_ = false;
                observed_.loading_memory.reset();
                external_progress_ = false;
                if (!stopping)
                    observed_.last_error = rpc_oom_ ? types::ErrorCode::EngineOom : types::ErrorCode::EngineCrashed;
                notify();
            }
            if (forced_leave_deadline_ && !exiting_) {
                if (registered_ && (!leave_pending_ || now >= *forced_leave_deadline_)) {
                    begin_exit(ExitReason::Left, true);
                }
            } else if (registered_ && !exiting_) {
                const bool growing = loading_ && last_growth_ > last_response_ && now - last_growth_ <= 5s;
                if (now - last_response_ >= (growing ? 15s : 5s)) begin_exit(ExitReason::InitiatorLost, true);
            }
            if (action_deadline_ && now >= *action_deadline_) {
                observed_.last_error = types::ErrorCode::DeployTimeout;
                measure_stop_.request_stop();
                if (!leave_requested_ && desired_ && desired_->action == types::Action::Measure)
                    observed_.node_state = types::NodeState::Idle;
                rpc_.stop(true);
                action_deadline_.reset();
            }
            if (exiting_) {
                if (!rpc_.active()) {
                    observed_.rpc_state = types::RpcState::Stopped;
                    co_await final_heartbeat();
                    co_return;
                }
            } else if (!forced_leave_deadline_) {
                reconcile();
                if (observed_.rpc_state == types::RpcState::Starting && !rpc_.stopping()) co_await probe_rpc();
            }
            monitor_timer_.expires_after(50ms);
            boost::system::error_code error;
            co_await monitor_timer_.async_wait(asio::redirect_error(asio::use_awaitable, error));
            if (error) co_return;
        }
    }

    asio::io_context& io_;
    AgentConfig config_;
    AgentCallbacks callbacks_;
    net::HttpClient client_;
    asio::steady_timer heartbeat_timer_;
    asio::steady_timer monitor_timer_;
    boost::beast::tcp_stream probe_;
    process::Cgroup group_;
    detail::RpcProcess rpc_;
    std::stop_source measure_stop_;
    Observed observed_;
    std::unique_ptr<log::SwarmLogger> logger_;
    std::optional<Observed> logged_;
    std::optional<detail::Desired> desired_;
    std::optional<types::DeploymentId> fenced_deployment_;
    std::map<types::Action, detail::Desired> attempted_;
    std::optional<Clock::time_point> action_deadline_;
    std::optional<Clock::time_point> forced_leave_deadline_;
    std::optional<ExitReason> exiting_;
    Clock::time_point next_memory_read_{};
    Clock::time_point last_response_{};
    Clock::time_point last_growth_{};
    std::chrono::milliseconds heartbeat_period_{1000};
    std::uint64_t oom_kills_ = 0;
    types::SequenceNumber last_reply_seq_ = 0;
    unsigned int pending_pulses_ = 0;
    std::string swarm_id_;
    std::string node_id_;
    std::string token_;
    bool started_ = false;
    bool registered_ = false;
    bool finished_ = false;
    bool leave_requested_ = false;
    bool leave_sent_ = false;
    bool leave_pending_ = false;
    bool rpc_oom_ = false;
    bool loading_ = false;
    bool memory_initialized_ = false;
    bool external_progress_ = false;
    bool logging_failed_ = false;
};

Agent::Agent(asio::io_context& context, AgentConfig config, AgentCallbacks callbacks)
    : session_(std::make_shared<Session>(context, std::move(config), std::move(callbacks))) {}
Agent::~Agent() { session_->stop(true); }
void Agent::start() { session_->start(); }
void Agent::request_leave(bool force) { session_->request_leave(force); }
void Agent::stop() { session_->stop(); }
void Agent::update_measurements(Measurements value) { session_->update_measurements(value); }
void Agent::begin_loading(types::DeploymentId id, LayerMemory layers) { session_->begin_loading(id, layers); }
Observed Agent::observed() const { return session_->observed(); }

}  // namespace swarm::agent
