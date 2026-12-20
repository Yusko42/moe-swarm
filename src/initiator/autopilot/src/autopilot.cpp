#include "autopilot/autopilot.hpp"

#include <algorithm>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/redirect_error.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <chrono>
#include <exception>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

#include "autopilot/detail/baseline_mode.hpp"
#include "autopilot/detail/loading_timeout.hpp"
#include "autopilot/detail/memory_verification.hpp"
#include "autopilot/detail/placement_verification.hpp"
#include "autopilot/detail/planner_bridge.hpp"
#include "dispatcher/chat_dispatcher.hpp"
#include "engine/engine.hpp"
#include "engine/launch_config.hpp"
#include "loop/event.hpp"
#include "loop/event_loop.hpp"
#include "loop/timer_service.hpp"
#include "model_profile.hpp"
#include "planner/planner.hpp"
#include "planner/prediction.hpp"
#include "process/cgroup.hpp"
#include "registry/node_registry.hpp"

namespace swarm::initiator::autopilot {

namespace {

[[nodiscard]] std::chrono::milliseconds phase_timeout(const AutopilotConfig& config, types::DeployPhase phase) {
    switch (phase) {
        case types::DeployPhase::Baseline:
            return config.timeouts.baseline;
        case types::DeployPhase::Measure:
            return config.timeouts.measure;
        case types::DeployPhase::Plan:
            return config.timeouts.plan;
        case types::DeployPhase::RpcStart:
            return config.timeouts.rpc_start;
        case types::DeployPhase::LoadingWeights:
            return config.timeouts.loading_weights;
        case types::DeployPhase::Warmup:
            return config.timeouts.warmup;
        case types::DeployPhase::Verify:
            return config.timeouts.verify;
    }
    return config.timeouts.verify;
}

[[nodiscard]] std::optional<types::DeployPhase> next_phase(types::DeployPhase phase) {
    switch (phase) {
        case types::DeployPhase::Baseline:
            return types::DeployPhase::Measure;
        case types::DeployPhase::Measure:
            return types::DeployPhase::Plan;
        case types::DeployPhase::Plan:
            return types::DeployPhase::RpcStart;
        case types::DeployPhase::RpcStart:
            return types::DeployPhase::LoadingWeights;
        case types::DeployPhase::LoadingWeights:
            return types::DeployPhase::Warmup;
        case types::DeployPhase::Warmup:
            return types::DeployPhase::Verify;
        case types::DeployPhase::Verify:
            return std::nullopt;
    }
    return std::nullopt;
}

enum class NodeEventKind : std::uint8_t { Joined, Left, Lost };

[[nodiscard]] std::string range_text(const LayerRange& range) {
    return "[" + std::to_string(range.first) + "," + std::to_string(range.end) + ")";
}

[[nodiscard]] std::string placement_failure_text(const detail::PlacementVerificationFailure& failure) {
    if (failure.reason == "deployment_mismatch") {
        std::string text = "Фактическая раскладка относится к другому deployment_id";
        if (failure.deployment_id_text.has_value()) {
            text += " (ожидается " + *failure.deployment_id_text + ")";
        }
        return text;
    }
    if (failure.reason == "output_node_mismatch") {
        return "Выходной слой размещён на узле " +
               (failure.observed_output_node.has_value() ? *failure.observed_output_node
                                                         : std::string{"<отсутствует>"}) +
               ", план ожидает " +
               (failure.expected_output_node.has_value() ? *failure.expected_output_node : std::string{"<неизвестно>"});
    }
    if (failure.reason == "empty_nodes") {
        return "Фактическая раскладка не содержит узлов";
    }
    if (failure.reason == "duplicate_node") {
        return "Дублирующийся узел в фактической раскладке: " + failure.node_id;
    }
    if (failure.reason == "unexpected_node") {
        return "Лишний узел в фактической раскладке: " + failure.node_id;
    }
    if (failure.reason == "empty_range") {
        return "Пустой диапазон слоёв в фактической раскладке узла " + failure.node_id;
    }
    if (failure.reason == "range_out_of_bounds") {
        return "Диапазон слоёв узла " + failure.node_id + " выходит за пределы модели";
    }
    if (failure.reason == "missing_node") {
        return "В фактической раскладке отсутствует узел " + failure.node_id;
    }
    if (failure.reason == "overlapping_ranges") {
        return "Пересекающиеся диапазоны слоёв в фактической раскладке (узел " + failure.node_id + ")";
    }
    if (failure.reason == "non_contiguous_coverage") {
        return "Непоследовательное покрытие слоёв в фактической раскладке (узел " + failure.node_id + ")";
    }
    if (failure.reason == "incomplete_coverage") {
        return "Диапазоны слоёв фактической раскладки не покрывают все слои модели";
    }
    if (failure.reason == "range_mismatch" && failure.planned_range.has_value() && failure.observed_range.has_value()) {
        return "Границы раскладки узла " + failure.node_id + " не совпали с планом: план " +
               range_text(*failure.planned_range) + ", факт " + range_text(*failure.observed_range);
    }
    if (failure.reason == "range_mismatch") {
        return "Границы раскладки узла " + failure.node_id + " не совпали с планом";
    }
    if (failure.reason == "node_count_mismatch") {
        return "Число узлов в фактической раскладке не совпадает с планом";
    }
    if (failure.reason == "invalid_total_layers") {
        return "Некорректное число слоёв модели для проверки раскладки";
    }
    return "Фактическая раскладка не совпала с планом";
}

}  // namespace

// The state machine lives here; Autopilot is a thin facade. A detached
// coroutine captures weak_from_this(), so the state may outlive the facade.
struct Autopilot::Impl : std::enable_shared_from_this<Autopilot::Impl> {
    AutopilotConfig config;
    Dependencies deps;
    types::SwarmState state = types::SwarmState::Idle;
    DeployContext current;
    types::DeploymentId next_deployment_id = 0;
    std::optional<types::ErrorCode> last_error;

    // Model metadata is read once per swarm lifetime; the GGUF header itself is
    // not retained (it holds the whole tokenizer vocabulary).
    std::optional<ModelProfile> model;
    std::optional<planner::PredictionProfile> prediction;
    // S1 is measured once per swarm lifetime.
    bool baseline_cached = false;
    engine::LoadMode baseline_load_mode = engine::LoadMode::None;
    std::unique_ptr<dispatcher::GenerationHandle> baseline_generation;
    std::unique_ptr<dispatcher::GenerationHandle> verify_generation;
    detail::PlannerInput planner_input;
    std::optional<process::Cgroup> deployment_cgroup;

    bool engine_stop_in_progress = false;
    bool start_pending = false;
    bool rebuild_pending = false;
    bool composition_changed_during_deploying = false;
    std::vector<std::function<void()>> after_engine_stop;
    struct PendingTransition {
        std::string node_id;
        types::DeploymentId deployment_id = kNoDeployment;
        std::uint64_t after_seq = 0;
    };
    std::vector<PendingTransition> pending_stop_nodes;
    std::vector<PendingTransition> disband_pending_nodes;
    std::chrono::steady_clock::time_point disband_deadline{};

    // Set by ~Autopilot. The injected dependencies are not owned by us and may
    // already be destroyed while a coroutine still holds this state alive.
    // Every resume point checks this flag.
    bool shutting_down = false;

    Impl(AutopilotConfig cfg, Dependencies value) : config(std::move(cfg)), deps(std::move(value)) {}

    void start_deployment();
    [[nodiscard]] bool advance_deployment_id();
    void request_disband();
    void publish_disband();
    void poll_disband();
    void finish_disband();
    void schedule_disband_poll();
    void handle_timer(std::uint64_t timer_id, types::DeploymentId deployment_id);

    void handle_node_event(NodeEventKind kind, std::string_view node_id);
    void handle_node_event_during_deploying(NodeEventKind kind, std::string_view node_id);
    void handle_node_event_during_ready(NodeEventKind kind, std::string_view node_id);
    void start_rebuild(bool force = false);
    void stop_engine_then(std::function<void()> continuation);
    [[nodiscard]] bool all_rpc_ready() const;

    void start_phase(types::DeployPhase phase);
    void advance_phase();
    void run_baseline_phase();
    void finish_baseline(types::DeploymentId deployment_id, std::optional<double> generation_tok_s);
    void cache_unavailable_baseline();
    std::set<std::string> measure_nodes;
    void run_measure_phase();
    void poll_measure();
    void run_plan_phase();
    void run_rpc_start_phase();
    void run_loading_phase();
    void run_warmup_phase();
    void run_verify_phase();
    void verify_placement_and_start_generation(types::DeploymentId deployment_id, PlacementProbeResult probed);
    void finish_verify_generation(types::DeploymentId deployment_id, const dispatcher::GenerationDone& result);
    void finish_verify_error(types::DeploymentId deployment_id, const dispatcher::GenerationFailure& failure);
    void wait_verify_memory(types::DeploymentId deployment_id, std::vector<std::string> expected_node_ids,
                            std::map<std::string, std::uint64_t> baseline_seq, double tok_s);
    void complete_deployment();
    void release_remote_rpcs();
    void abort_deployment(types::ErrorCode code, std::string_view reason);

    void handle_engine_ready(types::DeploymentId deployment_id);
    void handle_engine_failed(types::DeploymentId deployment_id, engine::EngineError error);
    void handle_engine_exited(types::DeploymentId deployment_id, types::ErrorCode code);

    void cancel_phase_timer();
    void cancel_generations();
    void notify(std::string_view message) const;
};

// -----------------------------------------------------------------------------
// Facade
// -----------------------------------------------------------------------------

Autopilot::Autopilot(AutopilotConfig config, Dependencies deps)
    : impl_(std::make_shared<Impl>(std::move(config), std::move(deps))) {}

Autopilot::~Autopilot() {
    // Order matters: flag first, so a coroutine resuming after this point bails
    // out instead of touching dependencies it does not own.
    impl_->shutting_down = true;
    impl_->cancel_phase_timer();
    impl_->cancel_generations();
}

void Autopilot::on_start() { impl_->start_deployment(); }

void Autopilot::on_disband() { impl_->request_disband(); }

void Autopilot::on_node_joined(std::string_view node_id) { impl_->handle_node_event(NodeEventKind::Joined, node_id); }

void Autopilot::on_node_left(std::string_view node_id) { impl_->handle_node_event(NodeEventKind::Left, node_id); }

void Autopilot::on_node_lost(std::string_view node_id) { impl_->handle_node_event(NodeEventKind::Lost, node_id); }

void Autopilot::on_engine_exited(types::DeploymentId deployment_id, types::ErrorCode code) {
    impl_->handle_engine_exited(deployment_id, code);
}

void Autopilot::on_timer(std::uint64_t timer_id, types::DeploymentId deployment_id) {
    impl_->handle_timer(timer_id, deployment_id);
}

types::SwarmState Autopilot::state() const noexcept { return impl_->state; }

types::DeployPhase Autopilot::phase() const noexcept { return impl_->current.phase; }

types::DeploymentId Autopilot::deployment_id() const noexcept { return impl_->current.deployment_id; }

std::optional<double> Autopilot::actual_tok_s() const noexcept { return impl_->current.actual_tok_s; }

std::optional<types::ErrorCode> Autopilot::last_error_code() const noexcept { return impl_->last_error; }

// -----------------------------------------------------------------------------
// State machine
// -----------------------------------------------------------------------------

void Autopilot::Impl::notify(std::string_view message) const {
    if (deps.on_console_message) {
        deps.on_console_message(message);
    }
}

void Autopilot::Impl::cancel_phase_timer() {
    if (current.timer_id != 0 && deps.timers != nullptr) {
        deps.timers->cancel(current.timer_id);
    }
    current.timer_id = 0;
}

void Autopilot::Impl::cancel_generations() {
    if (baseline_generation) {
        baseline_generation->cancel();
        baseline_generation.reset();
    }
    if (verify_generation) {
        verify_generation->cancel();
        verify_generation.reset();
    }
}

bool Autopilot::Impl::advance_deployment_id() {
    if (next_deployment_id >= types::kMaxDeploymentId) {
        abort_deployment(types::ErrorCode::ProtocolError, "Исчерпан диапазон идентификаторов развёртывания");
        return false;
    }
    ++next_deployment_id;
    return true;
}

void Autopilot::Impl::start_deployment() {
    // Invariant: the old and new model instances never coexist (§3.1).
    if (state == types::SwarmState::Deploying || state == types::SwarmState::Ready) {
        notify("Модель уже запущена\n");
        return;
    }
    if (state == types::SwarmState::Disbanding || state == types::SwarmState::Failed) {
        notify("Рой уже завершается\n");
        return;
    }
    if (engine_stop_in_progress) {
        start_pending = true;
        return;
    }

    last_error.reset();
    if (deps.registry != nullptr && deps.registry->base_measurement().has_value()) {
        baseline_cached = true;
    }
    if (!advance_deployment_id()) {
        return;
    }
    current = DeployContext{};
    current.deployment_id = next_deployment_id;
    state = types::SwarmState::Deploying;

    if (deps.registry != nullptr) {
        deps.registry->set_model_state(types::ModelState::Placing);
    }
    if (deps.dispatcher != nullptr) {
        dispatcher::ModelStatus status;
        status.availability = dispatcher::ModelAvailability::Placing;
        status.deployment_id = current.deployment_id;
        deps.dispatcher->set_model_status(status);
    }

    notify("Начало развёртывания");
    if (baseline_cached) {
        start_phase(types::DeployPhase::Measure);
    } else {
        start_phase(types::DeployPhase::Baseline);
    }
}

void Autopilot::Impl::request_disband() {
    if (state == types::SwarmState::Disbanding || state == types::SwarmState::Failed) {
        return;
    }

    cancel_phase_timer();
    start_pending = false;
    rebuild_pending = false;
    composition_changed_during_deploying = false;
    state = types::SwarmState::Disbanding;
    cancel_generations();
    if (deps.registry != nullptr) {
        deps.registry->set_model_state(types::ModelState::NotStarted);
    }
    if (deps.dispatcher != nullptr) {
        dispatcher::StopRequest request;
        request.code = types::ErrorCode::Disbanded;
        request.message = "Рой расформирован";
        deps.dispatcher->stop_all(request);
    }

    stop_engine_then([self = shared_from_this()] { self->publish_disband(); });
}

void Autopilot::Impl::publish_disband() {
    if (shutting_down || state != types::SwarmState::Disbanding) {
        return;
    }

    disband_pending_nodes.clear();
    if (deps.registry != nullptr) {
        for (const auto& node : deps.registry->snapshot()) {
            if (node.role != NodeRole::Neighbor) {
                continue;
            }
            const auto now = std::chrono::steady_clock::now();
            if (node.state == types::NodeState::Lost || node.state == types::NodeState::Left ||
                deps.registry->is_stale(node.node_id, now, AvailabilityContext::Ready)) {
                notify("Узел " + node.name + " недоступен, о роспуске не уведомлён\n");
                continue;
            }

            DesiredState desired;
            desired.deployment_id = current.deployment_id;
            desired.action = types::Action::Disband;
            const auto observed_seq = node.observed.seq;
            if (deps.registry->set_desired(node.node_id, desired)) {
                disband_pending_nodes.push_back(PendingTransition{node.node_id, current.deployment_id, observed_seq});
            }
        }
    }

    disband_deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds{3000};
    notify("Ожидание подтверждений роспуска\n");
    if (disband_pending_nodes.empty()) {
        poll_disband();
        return;
    }
    if (deps.timers == nullptr) {
        disband_deadline = std::chrono::steady_clock::now();
        poll_disband();
        return;
    }
    schedule_disband_poll();
}

void Autopilot::Impl::schedule_disband_poll() {
    cancel_phase_timer();
    Event event = TimerExpired{0, current.deployment_id};
    current.timer_id = deps.timers->schedule(std::chrono::milliseconds{100}, std::move(event));
}

void Autopilot::Impl::poll_disband() {
    if (state != types::SwarmState::Disbanding || shutting_down) {
        return;
    }

    auto pending = disband_pending_nodes.begin();
    while (pending != disband_pending_nodes.end()) {
        const auto node = deps.registry != nullptr ? deps.registry->find(pending->node_id) : std::nullopt;
        bool completed = false;
        if (node.has_value()) {
            const auto now = std::chrono::steady_clock::now();
            if (node->state == types::NodeState::Lost || node->state == types::NodeState::Left ||
                (deps.registry != nullptr &&
                 deps.registry->is_stale(pending->node_id, now, AvailabilityContext::Ready))) {
                notify("Узел " + node->name + " недоступен, о роспуске не уведомлён\n");
                completed = true;
            } else if (node->observed.seq > pending->after_seq &&
                       node->observed.deployment_id == pending->deployment_id &&
                       (node->observed.rpc_state == types::RpcState::Stopped ||
                        node->observed.rpc_state == types::RpcState::Absent)) {
                completed = true;
            }
        } else {
            completed = true;
        }
        if (completed) {
            pending = disband_pending_nodes.erase(pending);
        } else {
            ++pending;
        }
    }

    if (disband_pending_nodes.empty()) {
        finish_disband();
        return;
    }
    if (std::chrono::steady_clock::now() >= disband_deadline) {
        for (const auto& pending_node : disband_pending_nodes) {
            const auto node = deps.registry != nullptr ? deps.registry->find(pending_node.node_id) : std::nullopt;
            notify("Узел " + (node.has_value() ? node->name : pending_node.node_id) + " не подтвердил роспуск\n");
        }
        finish_disband();
        return;
    }
    schedule_disband_poll();
}

void Autopilot::Impl::finish_disband() {
    cancel_phase_timer();
    deployment_cgroup.reset();
    disband_pending_nodes.clear();
    notify("Рой расформирован\n");
    if (deps.on_shutdown) {
        deps.on_shutdown();
    }
}

void Autopilot::Impl::handle_timer(std::uint64_t timer_id, types::DeploymentId deployment_id) {
    // Both identifiers fence callbacks from previous phases and deployments.
    if (deployment_id != current.deployment_id || timer_id == 0 || timer_id != current.timer_id) {
        return;
    }
    if (state == types::SwarmState::Disbanding) {
        poll_disband();
        return;
    }
    if (state != types::SwarmState::Deploying) {
        return;
    }
    if (current.phase == types::DeployPhase::Baseline) {
        notify("Базовый замер не выполнен за отведённое время; развёртывание продолжается\n");
        finish_baseline(deployment_id, std::nullopt);
        return;
    }

    if (current.phase == types::DeployPhase::Measure) {
        poll_measure();
        return;
    }
    // A verify deadline means the probe never answered (ФТ-1 п.6.3).
    const auto code =
        current.phase == types::DeployPhase::Verify ? types::ErrorCode::ProbeTimeout : types::ErrorCode::DeployTimeout;
    abort_deployment(code, "Превышено время ожидания фазы");
}

void Autopilot::Impl::start_phase(types::DeployPhase phase) {
    cancel_phase_timer();
    current.phase = phase;
    current.phase_started_at = std::chrono::steady_clock::now();
    current.phase_timeout = phase_timeout(config, phase);
    if (phase == types::DeployPhase::LoadingWeights && current.placement.has_value() && deps.registry != nullptr) {
        std::error_code file_error;
        const auto model_size = std::filesystem::file_size(config.model_path, file_error);
        if (!file_error) {
            const auto records = deps.registry->snapshot();
            const auto ranges =
                detail::planned_ranges(*current.placement, planner_input.ids, planner_input.initiator_node_id);
            const auto estimated = detail::estimate_loading_timeout(model_size, current.placement->n_layers_total,
                                                                    ranges, records, planner_input.initiator_node_id);
            if (estimated.has_value()) {
                current.phase_timeout = *estimated;
            }
        }
    }

    if (deps.timers != nullptr && phase != types::DeployPhase::Measure) {
        Event event = TimerExpired{0, current.deployment_id};
        current.timer_id = deps.timers->schedule(current.phase_timeout, std::move(event));
    }

    switch (phase) {
        case types::DeployPhase::Baseline:
            run_baseline_phase();
            break;
        case types::DeployPhase::Measure:
            run_measure_phase();
            break;
        case types::DeployPhase::Plan:
            run_plan_phase();
            break;
        case types::DeployPhase::RpcStart:
            run_rpc_start_phase();
            break;
        case types::DeployPhase::LoadingWeights:
            run_loading_phase();
            break;
        case types::DeployPhase::Warmup:
            run_warmup_phase();
            break;
        case types::DeployPhase::Verify:
            run_verify_phase();
            break;
    }
}

void Autopilot::Impl::advance_phase() {
    const auto next = next_phase(current.phase);
    if (!next.has_value()) {
        complete_deployment();
        return;
    }
    start_phase(*next);
}

void Autopilot::Impl::run_baseline_phase() {
    if (deps.engine == nullptr || deps.loop == nullptr) {
        finish_baseline(current.deployment_id, std::nullopt);
        return;
    }

    engine::LaunchConfig launch;
    launch.model_path = config.model_path;
    launch.port = config.engine_port;
    std::error_code file_size_error;
    const auto model_size = std::filesystem::file_size(config.model_path, file_size_error);
    std::uint64_t memory_limit_bytes = 0;
    if (deps.registry != nullptr) {
        for (const auto& node : deps.registry->snapshot()) {
            if (node.role == NodeRole::Initiator) {
                memory_limit_bytes = node.memory_limit_bytes;
                break;
            }
        }
    }
    const auto model_size_bytes = file_size_error ? std::nullopt : std::optional<std::uint64_t>{model_size};
    baseline_load_mode = detail::baseline_load_mode(model_size_bytes, memory_limit_bytes);
    notify("Замер скорости одного ПК\n");
    launch.load_mode = baseline_load_mode;
    launch.deployment_id = current.deployment_id;

    const auto started = deps.engine->start(launch);
    if (!started.has_value()) {
        finish_baseline(current.deployment_id, std::nullopt);
        return;
    }

    const auto deployment_id = current.deployment_id;
    const auto timeout = phase_timeout(config, types::DeployPhase::Baseline);
    boost::asio::co_spawn(
        deps.loop->ioc(),
        [weak = weak_from_this(), deployment_id, timeout]() -> boost::asio::awaitable<void> {
            auto self = weak.lock();
            if (!self || self->shutting_down) {
                co_return;
            }
            const auto ready = co_await self->deps.engine->wait_ready(timeout);
            if (self->shutting_down || self->state != types::SwarmState::Deploying ||
                self->current.deployment_id != deployment_id || self->current.phase != types::DeployPhase::Baseline) {
                co_return;
            }
            if (!ready.has_value()) {
                self->finish_baseline(deployment_id, std::nullopt);
                co_return;
            }

            dispatcher::GenerationRequest request;
            request.deployment_id = deployment_id;
            request.payload = std::make_shared<const nlohmann::json>(nlohmann::json{
                {"messages", nlohmann::json::array({
                                 nlohmann::json{{"role", "user"},
                                                {"content",
                                                 "Объясни простыми словами, как работает компьютер, из каких основных "
                                                 "компонентов он состоит и за что отвечает каждый компонент"}},
                             })},
                {"max_new_tokens", 256},
            });

            dispatcher::GenerationCallbacks callbacks;
            callbacks.on_done = [weak, deployment_id](dispatcher::GenerationDone result) {
                if (auto locked = weak.lock(); locked && !locked->shutting_down) {
                    locked->finish_baseline(deployment_id, result.predicted_tok_s);
                }
            };
            callbacks.on_error = [weak, deployment_id](const dispatcher::GenerationFailure&) {
                if (auto locked = weak.lock(); locked && !locked->shutting_down) {
                    locked->finish_baseline(deployment_id, std::nullopt);
                }
            };
            self->baseline_generation = self->deps.engine->start_generation(request, std::move(callbacks));
            if (!self->baseline_generation) {
                self->finish_baseline(deployment_id, std::nullopt);
            }
        },
        boost::asio::detached);
}

void Autopilot::Impl::cache_unavailable_baseline() {
    if (baseline_cached) {
        return;
    }

    baseline_cached = true;
    if (deps.registry != nullptr) {
        BaseMeasurement measurement;
        measurement.mode = detail::baseline_measurement_mode(baseline_load_mode);
        measurement.captured_at = std::chrono::steady_clock::now();
        std::ignore = deps.registry->set_base_measurement(measurement);
    }
    notify("Один ПК: не измерено\n");
}

void Autopilot::Impl::finish_baseline(types::DeploymentId deployment_id, std::optional<double> generation_tok_s) {
    if (state != types::SwarmState::Deploying || current.deployment_id != deployment_id ||
        current.phase != types::DeployPhase::Baseline || baseline_cached) {
        return;
    }

    cancel_phase_timer();
    baseline_generation.reset();
    baseline_cached = true;
    current.baseline_done = true;

    if (deps.registry != nullptr) {
        BaseMeasurement measurement;
        measurement.mode = detail::baseline_measurement_mode(baseline_load_mode);
        measurement.gen_tps = generation_tok_s.value_or(0.0);
        measurement.captured_at = std::chrono::steady_clock::now();
        std::ignore = deps.registry->set_base_measurement(measurement);
    }

    if (generation_tok_s.has_value() && *generation_tok_s > 0.0) {
        notify("Один ПК: " + std::to_string(*generation_tok_s) + " т/с\n");
        if (baseline_load_mode == engine::LoadMode::Mmap) {
            notify("Режим одного ПК: RAM + SSD (mmap)\n");
        }
    } else {
        notify("Один ПК: не измерено\n");
    }

    stop_engine_then([weak = weak_from_this(), deployment_id]() {
        if (auto self = weak.lock(); self && !self->shutting_down && self->state == types::SwarmState::Deploying &&
                                     self->current.deployment_id == deployment_id &&
                                     self->current.phase == types::DeployPhase::Baseline) {
            self->advance_phase();
        }
    });
}

namespace {
bool available_for_measure(types::NodeState state) {
    return state == types::NodeState::Measuring || planner::eligible_for_layers(state);
}
}  // namespace

void Autopilot::Impl::run_measure_phase() {
    if (deps.registry == nullptr) {
        advance_phase();
        return;
    }

    measure_nodes.clear();
    DesiredState desired;
    desired.action = types::Action::Measure;
    desired.deployment_id = current.deployment_id;
    for (const auto& node : deps.registry->snapshot()) {
        if (node.role != NodeRole::Neighbor || !available_for_measure(node.state) ||
            node.observed.deployment_id >= current.deployment_id || node.desired.deployment_id > current.deployment_id)
            continue;
        if (deps.registry->set_desired(node.node_id, desired)) measure_nodes.insert(node.node_id);
    }
    poll_measure();
}

void Autopilot::Impl::poll_measure() {
    const auto deadline = current.phase_started_at + current.phase_timeout;
    const auto now = std::chrono::steady_clock::now();
    bool waiting = false;
    for (auto it = measure_nodes.begin(); it != measure_nodes.end();) {
        const auto node = deps.registry->find(*it);
        if (!node || !available_for_measure(node->state) || node->desired.action != types::Action::Measure ||
            node->desired.deployment_id != current.deployment_id) {
            it = measure_nodes.erase(it);
            continue;
        }
        const auto& observed = node->observed;
        const auto& sample = observed.measurements;
        const bool ready = observed.deployment_id == current.deployment_id && !observed.last_error &&
                           sample.complete() && sample.completed_at >= current.phase_started_at &&
                           sample.completed_at <= deadline;
        if (!ready && now >= deadline) {
            DesiredState stop;
            stop.action = types::Action::RpcStopped;
            stop.deployment_id = current.deployment_id;
            deps.registry->set_desired(*it, stop);
            it = measure_nodes.erase(it);
            continue;
        }
        waiting |= !ready;
        ++it;
    }
    if (!waiting) {
        notify("Измерения получены от соседей: " + std::to_string(measure_nodes.size()) + "\n");
        advance_phase();
        return;
    }
    if (!deps.timers) {
        abort_deployment(types::ErrorCode::ProtocolError, "Таймер измерений недоступен");
        return;
    }
    const auto next = std::min(deadline, now + std::chrono::milliseconds{100});
    current.timer_id = deps.timers->schedule(next - now, TimerExpired{0, current.deployment_id});
}

void Autopilot::Impl::run_plan_phase() {
    if (deps.registry == nullptr) {
        abort_deployment(types::ErrorCode::ProtocolError, "Реестр узлов недоступен");
        return;
    }

    if (!model.has_value()) {
        try {
            const auto header = read_gguf_header(config.model_path.string());
            model = build_profile(header, types::kContextLimit, KvCacheType::Q8_0);
            prediction = planner::build_prediction_profile(header, *model);
        } catch (const std::exception& error) {
            abort_deployment(types::ErrorCode::ProtocolError,
                             std::string("Не удалось прочитать модель: ") + error.what());
            return;
        }
    }

    auto records = deps.registry->snapshot();
    std::erase_if(records, [&](const NodeRecord& node) {
        return node.role == NodeRole::Neighbor &&
               (!measure_nodes.contains(node.node_id) || node.observed.deployment_id != current.deployment_id ||
                node.observed.last_error ||
                deps.registry->is_stale(node.node_id, std::chrono::steady_clock::now(),
                                        AvailabilityContext::Deploying));
    });
    planner_input = detail::build_planner_input(records);

    planner::Settings settings;
    settings.prediction = prediction;

    auto result = planner::plan(*model, planner_input.nodes, settings);
    if (!result.has_value()) {
        const auto& error = result.error();
        if (error.code == types::ErrorCode::InsufficientMemory) {
            const auto required = error.required_bytes.value_or(0) / types::kGib;
            const auto provided = error.provided_bytes / types::kGib;
            abort_deployment(types::ErrorCode::InsufficientMemory,
                             "Недостаточно оперативной памяти роя: требуется " + std::to_string(required) +
                                 " ГБ, предоставлено " + std::to_string(provided));
            return;
        }
        abort_deployment(error.code, "Планировщик отклонил раскладку");
        return;
    }

    current.placement = std::move(result.value());
    notify(detail::format_placement_summary(*current.placement, planner_input.ids, planner_input.initiator_node_id,
                                            records));
    advance_phase();
}

void Autopilot::Impl::run_rpc_start_phase() {
    if (deps.registry == nullptr || deps.loop == nullptr || !current.placement.has_value()) {
        abort_deployment(types::ErrorCode::ProtocolError, "Раскладка недоступна");
        return;
    }
    const auto ranges = detail::planned_ranges(*current.placement, planner_input.ids, planner_input.initiator_node_id);
    std::vector<std::string> planned_neighbours;
    planned_neighbours.reserve(ranges.size());
    pending_stop_nodes.clear();

    const auto records = deps.registry->snapshot();
    std::error_code file_error;
    const auto model_size = std::filesystem::file_size(config.model_path, file_error);
    const auto estimated_deadline =
        file_error ? std::optional<std::chrono::milliseconds>{}
                   : detail::estimate_loading_timeout(model_size, current.placement->n_layers_total, ranges, records,
                                                      planner_input.initiator_node_id);
    const auto loading_deadline = estimated_deadline.value_or(config.timeouts.loading_weights);

    for (const auto& item : ranges) {
        if (item.node_id == planner_input.initiator_node_id) {
            continue;
        }
        planned_neighbours.push_back(item.node_id);
        DesiredState desired;
        desired.deployment_id = current.deployment_id;
        desired.layers = item.range;
        desired.action = types::Action::RpcRunning;
        const auto record =
            std::ranges::find_if(records, [&](const NodeRecord& value) { return value.node_id == item.node_id; });
        const auto share = std::ranges::find_if(current.placement->rpc, [&](const planner::RpcShare& value) {
            return planner_input.ids.resolve(value.node_id).value_or("") == item.node_id;
        });
        if (record == records.end() || share == current.placement->rpc.end() || record->memory_limit_bytes == 0U ||
            record->caps.cores == 0U) {
            abort_deployment(types::ErrorCode::ProtocolError,
                             "Не удалось сформировать параметры RPC узла " + item.node_id);
            return;
        }
        desired.rpc = RpcLaunchParameters{
            .mem_limit_bytes = record->memory_limit_bytes,
            .rpc_mem_mib = share->rpc_mem_mib,
            .threads = record->caps.cores,
            .deadline = loading_deadline,
        };
        if (!deps.registry->set_desired(item.node_id, desired)) {
            abort_deployment(types::ErrorCode::ProtocolError, "Не удалось назначить слои узлу " + item.node_id);
            return;
        }
    }

    // A node that held RPC resources in the previous deployment must receive
    // an explicit stop action when it is no longer part of the new placement.
    // New RpcRunning actions fence old deployments on nodes that remain assigned.
    for (const auto& node : deps.registry->snapshot()) {
        if (node.role != NodeRole::Neighbor ||
            std::find(planned_neighbours.begin(), planned_neighbours.end(), node.node_id) != planned_neighbours.end()) {
            continue;
        }
        if (node.state == types::NodeState::Left) {
            continue;
        }
        const bool had_allocation = node.desired.layers.has_value() && node.desired.layers->count() > 0U;
        const bool rpc_may_be_active =
            node.observed.rpc_state != types::RpcState::Absent && node.observed.rpc_state != types::RpcState::Stopped;
        if (!had_allocation && !rpc_may_be_active && node.state != types::NodeState::Assigned) {
            continue;
        }

        DesiredState desired;
        const bool prepare_pending =
            (node.desired.action == types::Action::RpcRunning || node.desired.action == types::Action::RpcStopped) &&
            node.desired.deployment_id != kNoDeployment;
        const bool observed_deployment_available = node.observed.deployment_id != kNoDeployment;

        desired.deployment_id = prepare_pending || !observed_deployment_available ? node.desired.deployment_id
                                                                                  : node.observed.deployment_id;
        if (desired.deployment_id == kNoDeployment) {
            abort_deployment(types::ErrorCode::ProtocolError,
                             "Неизвестен deployment_id старого RPC узла " + node.node_id);
            return;
        }
        desired.action = types::Action::RpcStopped;
        if (!deps.registry->set_desired(node.node_id, desired)) {
            abort_deployment(types::ErrorCode::ProtocolError, "Не удалось освободить RPC узла " + node.node_id);
            return;
        }
        // Keep every stop pending. Unavailable nodes do not block the
        // deployment, but a node that returns before loading must report it.
        pending_stop_nodes.push_back(PendingTransition{node.node_id, desired.deployment_id, node.observed.seq});
    }
    // Poll until every planned neighbour reports Running with our deployment_id.
    // The phase timer (15 s) provides the outer deadline.
    const auto deployment_id = current.deployment_id;
    boost::asio::co_spawn(
        deps.loop->ioc(),
        [weak = weak_from_this(), deployment_id]() -> boost::asio::awaitable<void> {
            while (true) {
                auto self = weak.lock();
                if (!self || self->shutting_down) {
                    co_return;
                }
                if (self->state != types::SwarmState::Deploying) {
                    co_return;
                }
                if (self->current.deployment_id != deployment_id) {
                    co_return;
                }
                if (self->current.phase != types::DeployPhase::RpcStart) {
                    co_return;
                }
                if (self->all_rpc_ready()) {
                    self->advance_phase();
                    co_return;
                }
                boost::asio::steady_timer timer{self->deps.loop->ioc()};
                timer.expires_after(std::chrono::milliseconds{250});
                try {
                    co_await timer.async_wait(boost::asio::use_awaitable);
                } catch (const boost::system::system_error&) {
                    // Timer cancelled or io_context stopped — exit the poll loop.
                    co_return;
                }
            }
        },
        boost::asio::detached);
}

void Autopilot::Impl::run_loading_phase() {
    if (deps.engine == nullptr || deps.loop == nullptr || !current.placement.has_value()) {
        abort_deployment(types::ErrorCode::ProtocolError, "Движок недоступен");
        return;
    }

    if (deps.registry == nullptr) {
        abort_deployment(types::ErrorCode::ProtocolError, "Реестр узлов недоступен");
        return;
    }

    const auto records = deps.registry->snapshot();
    const auto launch = detail::build_launch_config(config.model_path, config.engine_port, *current.placement,
                                                    planner_input.ids, records, current.deployment_id);
    if (!detail::has_complete_rpc_topology(*current.placement, launch)) {
        abort_deployment(types::ErrorCode::ProtocolError, "RPC-топология не совпадает с планом размещения");
        return;
    }

    try {
        deployment_cgroup.emplace(process::Cgroup::current());
        deployment_cgroup->reset_memory_peak();
    } catch (const process::CgroupUnavailable& error) {
        abort_deployment(types::ErrorCode::CgroupUnavailable, error.what());
        return;
    }

    const auto started = deps.engine->start(launch);
    if (!started.has_value()) {
        const auto detail = deps.engine->status().spawn_error;
        abort_deployment(engine::to_error_code(started.error()),
                         "Не удалось запустить движок" + (detail.empty() ? std::string{} : ": " + detail));
        return;
    }

    const auto deployment_id = current.deployment_id;
    const auto timeout = current.phase_timeout;

    boost::asio::co_spawn(
        deps.loop->ioc(),
        [weak = weak_from_this(), deployment_id, timeout]() -> boost::asio::awaitable<void> {
            // self keeps the state alive across the suspension; shutting_down
            // tells us the facade (and possibly the dependencies) are gone.
            auto self = weak.lock();
            if (!self || self->shutting_down) {
                co_return;
            }
            auto result = co_await self->deps.engine->wait_ready(timeout);
            if (self->shutting_down) {
                co_return;
            }
            if (result.has_value()) {
                self->handle_engine_ready(deployment_id);
            } else {
                self->handle_engine_failed(deployment_id, result.error());
            }
        },
        boost::asio::detached);
}

void Autopilot::Impl::run_warmup_phase() {
    if (deps.engine == nullptr || deps.loop == nullptr) {
        abort_deployment(types::ErrorCode::ProtocolError, "Движок недоступен для прогрева");
        return;
    }

    const auto deployment_id = current.deployment_id;
    boost::asio::co_spawn(
        deps.loop->ioc(),
        [weak = weak_from_this(), deployment_id]() -> boost::asio::awaitable<void> {
            auto self = weak.lock();
            if (!self || self->shutting_down) {
                co_return;
            }
            const auto result = co_await self->deps.engine->probe();
            if (self->shutting_down || self->state != types::SwarmState::Deploying ||
                self->current.deployment_id != deployment_id || self->current.phase != types::DeployPhase::Warmup) {
                co_return;
            }
            if (!result.has_value()) {
                self->abort_deployment(engine::to_error_code(result.error()), "Не удалось прогреть граф модели");
                co_return;
            }
            if (result->output_tokens == 0) {
                self->abort_deployment(types::ErrorCode::ProbeTimeout, "Прогрев не сгенерировал токен");
                co_return;
            }
            self->advance_phase();
        },
        boost::asio::detached);
}

void Autopilot::Impl::run_verify_phase() {
    if (deps.registry == nullptr || deps.engine == nullptr || !current.placement.has_value()) {
        abort_deployment(types::ErrorCode::ProtocolError, "Раскладка или движок недоступны для проверки");
        return;
    }
    if (!deps.placement_probe) {
        abort_deployment(types::ErrorCode::PlacementMismatch, "Источник фактической раскладки не подключён");
        return;
    }

    const auto deployment_id = current.deployment_id;
    if (deps.loop == nullptr) {
        PlacementProbeStatus status = PlacementProbeStatus::Pending;
        if (deps.placement_probe_status) {
            try {
                status = deps.placement_probe_status();
            } catch (...) {
                status = PlacementProbeStatus::Failed;
            }
            if (status == PlacementProbeStatus::Failed) {
                std::string reason = "Диагностика фактической раскладки недоступна";
                if (deps.placement_probe_failure_reason) {
                    try {
                        const auto detail_reason = deps.placement_probe_failure_reason();
                        if (!detail_reason.empty()) {
                            reason += ": " + detail_reason;
                        }
                    } catch (...) {
                        reason += ": reason_unavailable";
                    }
                }
                abort_deployment(types::ErrorCode::PlacementMismatch, reason);
                return;
            }
        }
        std::optional<PlacementProbeResult> probed;
        try {
            probed = deps.placement_probe();
        } catch (const std::exception& error) {
            abort_deployment(types::ErrorCode::PlacementMismatch,
                             std::string("Не удалось получить фактическую раскладку: ") + error.what());
            return;
        } catch (...) {
            abort_deployment(types::ErrorCode::PlacementMismatch, "Не удалось получить фактическую раскладку");
            return;
        }
        if (!probed.has_value()) {
            abort_deployment(types::ErrorCode::PlacementMismatch, "Фактическая раскладка не получена");
            return;
        }
        verify_placement_and_start_generation(deployment_id, std::move(*probed));
        return;
    }

    // Engine diagnostics are drained asynchronously and can become complete
    // slightly after /health and Warmup. Poll the probe until the phase
    // deadline (with a small margin so absence maps to PlacementMismatch
    // rather than racing the generic phase timer). Deterministic failures
    // reported by placement_probe_status abort immediately.
    const auto stop_at = current.phase_started_at + current.phase_timeout -
                         std::min(std::chrono::milliseconds{25}, current.phase_timeout / 4);
    boost::asio::co_spawn(
        deps.loop->ioc(),
        [weak = weak_from_this(), deployment_id, stop_at]() -> boost::asio::awaitable<void> {
            while (true) {
                auto self = weak.lock();
                if (!self || self->shutting_down || self->state != types::SwarmState::Deploying ||
                    self->current.deployment_id != deployment_id || self->current.phase != types::DeployPhase::Verify) {
                    co_return;
                }

                PlacementProbeStatus status = PlacementProbeStatus::Pending;
                if (self->deps.placement_probe_status) {
                    try {
                        status = self->deps.placement_probe_status();
                    } catch (...) {
                        status = PlacementProbeStatus::Failed;
                    }
                    if (status == PlacementProbeStatus::Failed) {
                        std::string reason = "Диагностика фактической раскладки недоступна";
                        if (self->deps.placement_probe_failure_reason) {
                            try {
                                const auto detail_reason = self->deps.placement_probe_failure_reason();
                                if (!detail_reason.empty()) {
                                    reason += ": " + detail_reason;
                                }
                            } catch (...) {
                                reason += ": reason_unavailable";
                            }
                        }
                        self->abort_deployment(types::ErrorCode::PlacementMismatch, reason);
                        co_return;
                    }
                }

                std::optional<PlacementProbeResult> probed;
                try {
                    probed = self->deps.placement_probe();
                } catch (const std::exception& error) {
                    self->abort_deployment(types::ErrorCode::PlacementMismatch,
                                           std::string("Не удалось получить фактическую раскладку: ") + error.what());
                    co_return;
                } catch (...) {
                    self->abort_deployment(types::ErrorCode::PlacementMismatch,
                                           "Не удалось получить фактическую раскладку");
                    co_return;
                }

                if (probed.has_value()) {
                    self->verify_placement_and_start_generation(deployment_id, std::move(*probed));
                    co_return;
                }
                if (self->deps.placement_probe_status && status == PlacementProbeStatus::Ready) {
                    self->abort_deployment(types::ErrorCode::PlacementMismatch,
                                           "Фактическая раскладка не получена при готовой диагностике");
                    co_return;
                }

                const auto now = std::chrono::steady_clock::now();
                if (now >= stop_at) {
                    self->abort_deployment(types::ErrorCode::PlacementMismatch,
                                           "Фактическая раскладка не получена: диагностика движка недоступна");
                    co_return;
                }
                auto wait = std::min(std::chrono::milliseconds{25},
                                     std::chrono::duration_cast<std::chrono::milliseconds>(stop_at - now));
                if (wait <= std::chrono::milliseconds::zero()) {
                    wait = std::chrono::milliseconds{1};
                }
                boost::asio::steady_timer timer{self->deps.loop->ioc()};
                timer.expires_after(wait);
                boost::system::error_code ec;
                co_await timer.async_wait(boost::asio::redirect_error(boost::asio::use_awaitable, ec));
                if (ec) {
                    co_return;
                }
            }
        },
        boost::asio::detached);
}

void Autopilot::Impl::verify_placement_and_start_generation(types::DeploymentId deployment_id,
                                                            PlacementProbeResult probed) {
    if (shutting_down || state != types::SwarmState::Deploying || current.deployment_id != deployment_id ||
        current.phase != types::DeployPhase::Verify) {
        return;
    }
    if (deps.registry == nullptr || deps.engine == nullptr || !current.placement.has_value()) {
        abort_deployment(types::ErrorCode::ProtocolError, "Раскладка или движок недоступны для проверки");
        return;
    }

    const auto expected =
        detail::planned_ranges(*current.placement, planner_input.ids, planner_input.initiator_node_id);
    const auto expected_output =
        detail::planned_output_node_id(*current.placement, planner_input.ids, planner_input.initiator_node_id);
    if (!expected_output.has_value()) {
        abort_deployment(types::ErrorCode::PlacementMismatch, "Не удалось определить узел выходного слоя из плана");
        return;
    }
    if (const auto failure = detail::verify_placement_probe(probed, deployment_id, expected,
                                                            current.placement->n_layers_total, expected_output);
        failure.has_value()) {
        abort_deployment(types::ErrorCode::PlacementMismatch, placement_failure_text(*failure));
        return;
    }

    // All structural and plan checks passed: record verified ranges for every
    // planned node (including the initiator when it owns layers).
    for (const auto& planned : expected) {
        const auto actual = std::ranges::find_if(
            probed.nodes, [&planned](const ObservedLayers& item) { return item.node_id == planned.node_id; });
        if (actual == probed.nodes.end() ||
            !deps.registry->mark_verified(planned.node_id, deployment_id, actual->range) ||
            deps.registry->placement_mismatch(planned.node_id)) {
            abort_deployment(types::ErrorCode::PlacementMismatch,
                             "Раскладка узла " + planned.node_id + " не совпала с планом");
            return;
        }
    }

    dispatcher::GenerationRequest request;
    request.deployment_id = deployment_id;
    request.payload = std::make_shared<const nlohmann::json>(nlohmann::json{
        {"messages", nlohmann::json::array({
                         nlohmann::json{{"role", "user"},
                                        {"content",
                                         "Объясни простыми словами, как работает компьютер, из каких основных "
                                         "компонентов он состоит и за что отвечает каждый компонент"}},
                     })},
        {"max_new_tokens", 256},
        {"temperature", 0},
    });

    dispatcher::GenerationCallbacks callbacks;
    callbacks.on_done = [weak = weak_from_this(), deployment_id](const dispatcher::GenerationDone& result) {
        auto self = weak.lock();
        if (!self || self->shutting_down || self->state != types::SwarmState::Deploying ||
            self->current.deployment_id != deployment_id || self->current.phase != types::DeployPhase::Verify) {
            return;
        }
        self->finish_verify_generation(deployment_id, result);
    };
    callbacks.on_error = [weak = weak_from_this(), deployment_id](const dispatcher::GenerationFailure& failure) {
        auto self = weak.lock();
        if (!self || self->shutting_down || self->state != types::SwarmState::Deploying ||
            self->current.deployment_id != deployment_id || self->current.phase != types::DeployPhase::Verify) {
            return;
        }
        self->finish_verify_error(deployment_id, failure);
    };

    verify_generation = deps.engine->start_generation(request, std::move(callbacks));
    if (!verify_generation) {
        abort_deployment(types::ErrorCode::ProbeTimeout, "Не удалось запустить пробный запрос");
    }
}

void Autopilot::Impl::finish_verify_generation(types::DeploymentId deployment_id,
                                               const dispatcher::GenerationDone& result) {
    if (shutting_down || state != types::SwarmState::Deploying || current.deployment_id != deployment_id ||
        current.phase != types::DeployPhase::Verify) {
        return;
    }
    if (deps.registry == nullptr || !current.placement.has_value()) {
        abort_deployment(types::ErrorCode::ProtocolError, "Реестр или раскладка недоступны для проверки памяти");
        return;
    }
    // Capture neighbor sequence numbers at the GenerationDone boundary, before
    // any additional processing (e.g. reading the initiator cgroup), so a
    // heartbeat that arrived after generation completion is not mistaken for
    // pre-generation telemetry.
    const auto generation_done_snapshot = deps.registry->snapshot();
    verify_generation.reset();
    if (result.output_tokens == 0 || result.predicted_tok_s <= 0.0) {
        abort_deployment(types::ErrorCode::ProbeTimeout, "Пробный запрос не вернул токены");
        return;
    }

    const auto expected =
        detail::planned_ranges(*current.placement, planner_input.ids, planner_input.initiator_node_id);
    const bool initiator_owns_layers = std::ranges::any_of(
        expected, [this](const detail::PlannedRange& item) { return item.node_id == planner_input.initiator_node_id; });

    // Memory usage is verified after the trial generation: the initiator
    // cgroup peak descriptor was kept open since LoadingWeights.
    if (initiator_owns_layers) {
        try {
            if (!deployment_cgroup.has_value()) {
                abort_deployment(types::ErrorCode::CgroupUnavailable, "Дескриптор cgroup развёртывания недоступен");
                return;
            }
            const auto metrics = deployment_cgroup->read_metrics();
            if (!metrics.limits.memory_max.has_value()) {
                abort_deployment(types::ErrorCode::CgroupUnavailable, "Не удалось определить лимит памяти инициатора");
                return;
            }
            if (!deps.registry->update_memory_telemetry(planner_input.initiator_node_id, deployment_id,
                                                        MemoryTelemetry{
                                                            .current_bytes = metrics.memory_current,
                                                            .limit_bytes = metrics.limits.memory_max.value(),
                                                            .peak_bytes = metrics.memory_peak,
                                                        })) {
                abort_deployment(types::ErrorCode::CgroupUnavailable,
                                 "Не удалось получить телеметрию памяти инициатора");
                return;
            }
        } catch (const process::CgroupUnavailable& error) {
            abort_deployment(types::ErrorCode::CgroupUnavailable, error.what());
            return;
        }
    }
    deployment_cgroup.reset();

    std::vector<std::string> expected_node_ids;
    expected_node_ids.reserve(expected.size());
    std::map<std::string, std::uint64_t> baseline_seq;
    const auto& snapshot = generation_done_snapshot;
    for (const auto& planned : expected) {
        expected_node_ids.push_back(planned.node_id);
        if (planned.node_id == planner_input.initiator_node_id) {
            continue;
        }
        const auto record = std::ranges::find_if(
            snapshot, [&planned](const NodeRecord& item) { return item.node_id == planned.node_id; });
        if (record == snapshot.end()) {
            abort_deployment(types::ErrorCode::ProtocolError,
                             "Узел " + planned.node_id + " отсутствует в реестре после пробной генерации");
            return;
        }
        baseline_seq.emplace(planned.node_id, record->observed.seq);
    }
    wait_verify_memory(deployment_id, std::move(expected_node_ids), std::move(baseline_seq), result.predicted_tok_s);
}

void Autopilot::Impl::wait_verify_memory(types::DeploymentId deployment_id, std::vector<std::string> expected_node_ids,
                                         std::map<std::string, std::uint64_t> baseline_seq, double tok_s) {
    if (shutting_down || state != types::SwarmState::Deploying || current.deployment_id != deployment_id ||
        current.phase != types::DeployPhase::Verify) {
        return;
    }
    if (deps.registry == nullptr || deps.loop == nullptr) {
        abort_deployment(types::ErrorCode::ProtocolError, "Реестр или цикл событий недоступны для проверки памяти");
        return;
    }
    if (baseline_seq.empty()) {
        if (const auto memory_failure =
                detail::verify_memory_telemetry(expected_node_ids, deps.registry->snapshot(), deployment_id, {});
            memory_failure.has_value()) {
            abort_deployment(memory_failure->code, "Проверка памяти узла " + memory_failure->node_id +
                                                       " не пройдена: " + memory_failure->reason);
            return;
        }
        current.actual_tok_s = tok_s;
        complete_deployment();
        return;
    }

    const auto stop_at = current.phase_started_at + current.phase_timeout -
                         std::min(std::chrono::milliseconds{25}, current.phase_timeout / 4);
    boost::asio::co_spawn(
        deps.loop->ioc(),
        [weak = weak_from_this(), deployment_id, expected_node_ids = std::move(expected_node_ids),
         baseline_seq = std::move(baseline_seq), tok_s, stop_at]() -> boost::asio::awaitable<void> {
            while (true) {
                auto self = weak.lock();
                if (!self || self->shutting_down || self->state != types::SwarmState::Deploying ||
                    self->current.deployment_id != deployment_id || self->current.phase != types::DeployPhase::Verify) {
                    co_return;
                }
                const auto snapshot = self->deps.registry->snapshot();
                bool fresh = true;
                for (const auto& entry : baseline_seq) {
                    const auto& node_id = entry.first;
                    const auto after_seq = entry.second;
                    const auto record = std::ranges::find_if(
                        snapshot, [&node_id](const NodeRecord& item) { return item.node_id == node_id; });
                    if (record == snapshot.end()) {
                        self->abort_deployment(types::ErrorCode::ProtocolError,
                                               "Узел " + node_id + " отсутствует в реестре после пробной генерации");
                        co_return;
                    }
                    if (record->observed.seq <= after_seq) {
                        fresh = false;
                    }
                }
                if (fresh) {
                    if (const auto memory_failure =
                            detail::verify_memory_telemetry(expected_node_ids, snapshot, deployment_id, baseline_seq);
                        memory_failure.has_value()) {
                        self->abort_deployment(memory_failure->code, "Проверка памяти узла " + memory_failure->node_id +
                                                                         " не пройдена: " + memory_failure->reason);
                        co_return;
                    }
                    self->current.actual_tok_s = tok_s;
                    self->complete_deployment();
                    co_return;
                }
                const auto now = std::chrono::steady_clock::now();
                if (now >= stop_at) {
                    self->abort_deployment(types::ErrorCode::CgroupUnavailable,
                                           "Не получена свежая телеметрия памяти соседей после пробной генерации");
                    co_return;
                }
                auto wait = std::min(std::chrono::milliseconds{25},
                                     std::chrono::duration_cast<std::chrono::milliseconds>(stop_at - now));
                if (wait <= std::chrono::milliseconds::zero()) {
                    wait = std::chrono::milliseconds{1};
                }
                boost::asio::steady_timer timer{self->deps.loop->ioc()};
                timer.expires_after(wait);
                boost::system::error_code ec;
                co_await timer.async_wait(boost::asio::redirect_error(boost::asio::use_awaitable, ec));
                if (ec) {
                    co_return;
                }
            }
        },
        boost::asio::detached);
}

void Autopilot::Impl::finish_verify_error(types::DeploymentId deployment_id,
                                          const dispatcher::GenerationFailure& failure) {
    if (shutting_down || state != types::SwarmState::Deploying || current.deployment_id != deployment_id ||
        current.phase != types::DeployPhase::Verify) {
        return;
    }
    verify_generation.reset();
    abort_deployment(failure.code, "Пробный запрос завершился ошибкой: " + failure.message);
}

void Autopilot::Impl::complete_deployment() {
    cancel_phase_timer();

    const auto predicted = current.placement.has_value() ? current.placement->predicted_tok_s : 0.0;
    const auto reported = current.actual_tok_s.value_or(predicted);

    const bool composition_changed = composition_changed_during_deploying;
    const bool rebuild_completed = rebuild_pending && !composition_changed;
    if (deps.registry != nullptr) {
        const auto model_state = composition_changed ? types::ModelState::RebuildPending : types::ModelState::Ready;
        deps.registry->set_model_state(model_state);
    }
    state = types::SwarmState::Ready;
    if (deps.dispatcher != nullptr) {
        if (rebuild_completed) {
            deps.dispatcher->on_rebuild_ready(current.deployment_id, predicted);
        } else if (rebuild_pending || composition_changed) {
            dispatcher::ModelStatus status;
            status.availability = dispatcher::ModelAvailability::RebuildPending;
            status.deployment_id = current.deployment_id;
            status.predicted_tok_s = predicted;
            deps.dispatcher->set_model_status(status);
        } else {
            dispatcher::ModelStatus status;
            status.availability = dispatcher::ModelAvailability::Ready;
            status.deployment_id = current.deployment_id;
            status.predicted_tok_s = predicted;
            deps.dispatcher->set_model_status(status);
        }
    }

    notify("Модель готова. Скорость генерации " + std::to_string(reported) + " т/с\n");

    rebuild_pending = false;
    if (composition_changed_during_deploying) {
        composition_changed_during_deploying = false;
        notify("Состав роя изменился во время развёртывания. Запускается перестройка\n");
        start_rebuild();
    }
}

void Autopilot::Impl::stop_engine_then(std::function<void()> continuation) {
    if (deps.engine == nullptr || deps.loop == nullptr) {
        if (continuation) {
            continuation();
        }
        return;
    }

    if (engine_stop_in_progress) {
        after_engine_stop.push_back(std::move(continuation));
        return;
    }

    engine_stop_in_progress = true;
    after_engine_stop.push_back(std::move(continuation));
    boost::asio::co_spawn(
        deps.loop->ioc(),
        [self = shared_from_this()]() -> boost::asio::awaitable<void> {
            co_await self->deps.engine->stop();
            self->engine_stop_in_progress = false;
            auto continuations = std::move(self->after_engine_stop);
            self->after_engine_stop.clear();
            if (self->shutting_down) {
                co_return;
            }
            for (auto& callback : continuations) {
                if (callback) {
                    callback();
                }
            }
            if (self->start_pending && !self->rebuild_pending) {
                self->start_pending = false;
                self->start_deployment();
            }
        },
        boost::asio::detached);
}

void Autopilot::Impl::release_remote_rpcs() {
    if (deps.registry == nullptr) {
        return;
    }

    for (const auto& node : deps.registry->snapshot()) {
        if (node.role != NodeRole::Neighbor || node.state == types::NodeState::Left) {
            continue;
        }

        const bool prepare_pending = node.desired.action == types::Action::RpcRunning;
        const bool rpc_may_be_active =
            node.observed.rpc_state != types::RpcState::Absent && node.observed.rpc_state != types::RpcState::Stopped;
        const bool has_allocation = node.desired.layers.has_value() && node.desired.layers->count() > 0U;
        if (!prepare_pending && !rpc_may_be_active && !has_allocation && node.state != types::NodeState::Assigned) {
            continue;
        }

        // Stop the deployment being prepared, or the deployment currently
        // observed on the node. This also cancels an unfinished start after a later failure.
        const bool observed_deployment_available = node.observed.deployment_id != kNoDeployment;
        const bool desired_deployment_available = node.desired.deployment_id != kNoDeployment;

        const std::uint64_t deployment_id =
            rpc_may_be_active && observed_deployment_available ? node.observed.deployment_id
            : prepare_pending && desired_deployment_available  ? node.desired.deployment_id
            : observed_deployment_available                    ? node.observed.deployment_id
            : desired_deployment_available                     ? node.desired.deployment_id
                                                               : kNoDeployment;

        if (deployment_id == kNoDeployment) {
            notify("Не удалось определить deployment_id RPC узла " + node.node_id + " для освобождения\n");
            continue;
        }

        DesiredState desired;
        desired.deployment_id = deployment_id;
        desired.action = types::Action::RpcStopped;
        if (!deps.registry->set_desired(node.node_id, desired)) {
            notify("Не удалось остановить RPC узла " + node.node_id + "\n");
        }
    }
}

void Autopilot::Impl::abort_deployment(types::ErrorCode code, std::string_view reason) {
    cancel_phase_timer();
    cancel_generations();
    deployment_cgroup.reset();

    if (deps.registry != nullptr) {
        deps.registry->set_model_state(types::ModelState::NotStarted);
    }
    const bool failed_rebuild = rebuild_pending;
    if (deps.dispatcher != nullptr) {
        if (failed_rebuild) {
            deps.dispatcher->on_rebuild_failed(code, std::string(reason));
        } else {
            dispatcher::StopRequest request;
            request.code = code;
            request.message = std::string(reason);
            deps.dispatcher->stop_all(request);
        }
    }

    last_error = code;
    state = types::SwarmState::Idle;
    const auto last_deployment_id = current.deployment_id;
    current = DeployContext{};
    current.deployment_id = last_deployment_id;
    rebuild_pending = false;
    composition_changed_during_deploying = false;

    notify(std::string(reason) + "\n");
    stop_engine_then([weak = weak_from_this()] {
        if (auto self = weak.lock(); self && !self->shutting_down) {
            self->release_remote_rpcs();
        }
    });
}

void Autopilot::Impl::handle_engine_ready(types::DeploymentId deployment_id) {
    if (deployment_id != current.deployment_id) {
        return;
    }
    if (state != types::SwarmState::Deploying || current.phase != types::DeployPhase::LoadingWeights) {
        return;
    }
    advance_phase();
}

void Autopilot::Impl::handle_engine_failed(types::DeploymentId deployment_id, engine::EngineError error) {
    if (deployment_id != current.deployment_id) {
        return;
    }
    if (state != types::SwarmState::Deploying || current.phase != types::DeployPhase::LoadingWeights) {
        return;
    }
    abort_deployment(engine::to_error_code(error),
                     std::string("Движок не готов: ") + std::string(engine::to_string(error)));
}

void Autopilot::Impl::handle_engine_exited(types::DeploymentId deployment_id, types::ErrorCode code) {
    if (shutting_down || state == types::SwarmState::Disbanding || state == types::SwarmState::Failed) {
        return;
    }
    if (deployment_id != 0 && deployment_id != current.deployment_id) {
        return;
    }
    if (state == types::SwarmState::Idle) {
        return;
    }
    if (state == types::SwarmState::Deploying) {
        // Baseline failures are handled by wait_ready/finish_baseline: they
        // must not abort the deployment. Other phases with a running engine
        // (LoadingWeights/Warmup/Verify) can fail fast; their own callbacks
        // ignore late completions after the state returns to Idle.
        if (current.phase != types::DeployPhase::LoadingWeights && current.phase != types::DeployPhase::Warmup &&
            current.phase != types::DeployPhase::Verify) {
            return;
        }
    } else if (state != types::SwarmState::Ready) {
        return;
    }

    const auto reason = code == types::ErrorCode::EngineOom ? "Движок остановлен из-за нехватки памяти"
                                                            : "Движок неожиданно завершился";
    abort_deployment(code, reason);
}

// -----------------------------------------------------------------------------
// Composition changes
// -----------------------------------------------------------------------------

void Autopilot::Impl::handle_node_event(NodeEventKind kind, std::string_view node_id) {
    switch (state) {
        case types::SwarmState::Idle:
            // Node is added/removed in the registry; the model is not running.
            // The next /start will use the current composition.
            break;
        case types::SwarmState::Deploying:
            handle_node_event_during_deploying(kind, node_id);
            break;
        case types::SwarmState::Ready:
            handle_node_event_during_ready(kind, node_id);
            break;
        case types::SwarmState::Disbanding:
        case types::SwarmState::Failed:
            break;
    }
}

void Autopilot::Impl::handle_node_event_during_deploying(NodeEventKind kind, std::string_view node_id) {
    if (kind == NodeEventKind::Lost) {
        // Stop the old assignment immediately: planning now waits for other nodes.
        if (deps.registry) {
            const auto lost = deps.registry->find(std::string{node_id});
            if (lost && lost->desired.deployment_id != kNoDeployment &&
                (lost->desired.action == types::Action::RpcRunning || lost->desired.action == types::Action::Measure)) {
                DesiredState stop;
                stop.action = types::Action::RpcStopped;
                stop.deployment_id = lost->desired.deployment_id;
                deps.registry->set_desired(lost->node_id, stop);
            }
        }
        // FT-1 p.6.2: exclude the node, restart from measure.
        // The lost node is already marked Lost in the registry, so
        // build_planner_input will filter it out on the next attempt.
        notify("Узел " + std::string(node_id) + " недоступен. Размещение начато заново");
        composition_changed_during_deploying = false;
        start_rebuild(true);
        return;
    }
    // Membership changes are coalesced and applied after this deployment.
    composition_changed_during_deploying = true;
}

void Autopilot::Impl::handle_node_event_during_ready(NodeEventKind kind, std::string_view node_id) {
    notify("Узел " + std::string(node_id) + ": изменение состава, перестройка роя");
    if (rebuild_pending && kind != NodeEventKind::Lost) {
        return;
    }
    rebuild_pending = true;
    if (deps.dispatcher == nullptr) {
        // No dispatcher wired: rebuild immediately.
        start_rebuild();
        return;
    }
    // FT-4 p.3.5 / FT-6: drain the active answer before rebuilding,
    // except for a lost node where the backend is already dead.
    const auto policy = (kind == NodeEventKind::Lost) ? dispatcher::RebuildPolicy::RestartActive
                                                      : dispatcher::RebuildPolicy::DrainActive;
    const auto notice = (kind == NodeEventKind::Lost) ? types::NoticeCode::NodeLost : types::NoticeCode::RebuildPending;

    if (deps.registry != nullptr) {
        deps.registry->set_model_state(types::ModelState::RebuildPending);
    }
    dispatcher::RebuildRequest request;
    request.policy = policy;
    request.notice = notice;
    request.on_drained = [weak = weak_from_this()]() {
        auto self = weak.lock();
        if (!self || self->shutting_down) {
            return;
        }
        if (self->deps.dispatcher != nullptr &&
            self->deps.dispatcher->snapshot().model.availability == dispatcher::ModelAvailability::NotStarted) {
            self->abort_deployment(types::ErrorCode::RecoveryFailed,
                                   "Повторная перестройка невозможна: исчерпан лимит попыток восстановления");
            return;
        }
        self->start_rebuild();
    };
    deps.dispatcher->begin_rebuild(std::move(request));
}

void Autopilot::Impl::start_rebuild(bool force) {
    if (!force && rebuild_pending && state == types::SwarmState::Deploying) {
        return;
    }
    // S1 is a one-shot measurement per swarm. If membership changes while it
    // is running, cache an unavailable result instead of measuring again.
    if (state == types::SwarmState::Deploying && current.phase == types::DeployPhase::Baseline) {
        cache_unavailable_baseline();
    }
    // A rebuild is a fresh deployment with an incremented deployment_id.
    // The old and new engine instances never coexist (§3.1).
    rebuild_pending = true;
    cancel_phase_timer();
    cancel_generations();

    if (!advance_deployment_id()) {
        return;
    }
    current = DeployContext{};
    current.deployment_id = next_deployment_id;

    state = types::SwarmState::Deploying;
    if (deps.registry != nullptr) {
        deps.registry->set_model_state(types::ModelState::Placing);
    }
    if (deps.dispatcher != nullptr) {
        const auto dispatcher_state = deps.dispatcher->snapshot().model;
        if (dispatcher_state.availability == dispatcher::ModelAvailability::Ready ||
            dispatcher_state.availability == dispatcher::ModelAvailability::Placing) {
            dispatcher::ModelStatus status = dispatcher_state;
            status.availability = dispatcher::ModelAvailability::RebuildPending;
            deps.dispatcher->set_model_status(status);
        }
    }
    // Baseline (S1) is never repeated (FT-1 p.4.1).
    const auto deployment_id = current.deployment_id;
    stop_engine_then([weak = weak_from_this(), deployment_id]() {
        auto self = weak.lock();
        if (!self || self->shutting_down || self->state != types::SwarmState::Deploying ||
            self->current.deployment_id != deployment_id) {
            return;
        }
        self->start_phase(types::DeployPhase::Measure);
    });
}

bool Autopilot::Impl::all_rpc_ready() const {
    if (deps.registry == nullptr || !current.placement.has_value()) {
        return true;
    }
    const auto ranges = detail::planned_ranges(*current.placement, planner_input.ids, planner_input.initiator_node_id);
    for (const auto& item : ranges) {
        if (item.node_id == planner_input.initiator_node_id) {
            continue;
        }
        auto record = deps.registry->find(item.node_id);
        if (!record.has_value()) {
            return false;
        }
        if (record->desired.deployment_id != current.deployment_id || !record->desired.layers.has_value() ||
            *record->desired.layers != item.range) {
            return false;
        }
        if (record->observed.rpc_state != types::RpcState::Running) {
            return false;
        }
        if (record->observed.deployment_id != current.deployment_id) {
            return false;
        }
    }

    // Do not load weights until every available excluded old RPC reports
    // a fresh heartbeat confirming that the process is no longer running.
    // Keep unavailable nodes in the pending set: if one returns during this
    // deployment, its stop must be observed before loading starts.
    const auto now = std::chrono::steady_clock::now();
    for (const auto& pending : pending_stop_nodes) {
        const auto record = deps.registry->find(pending.node_id);
        if (!record.has_value()) {
            return false;
        }
        if (record->state == types::NodeState::Lost || record->state == types::NodeState::Left ||
            deps.registry->is_stale(pending.node_id, now, AvailabilityContext::Deploying)) {
            continue;
        }
        if (record->observed.seq <= pending.after_seq || record->observed.deployment_id != pending.deployment_id ||
            (record->observed.rpc_state != types::RpcState::Absent &&
             record->observed.rpc_state != types::RpcState::Stopped)) {
            return false;
        }
    }
    return true;
}

}  // namespace swarm::initiator::autopilot
