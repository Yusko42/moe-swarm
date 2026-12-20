#include "dispatcher/chat_dispatcher.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "dispatcher/detail/request_id_hash.hpp"
#include "dispatcher/detail/request_queue.hpp"
#include "dispatcher/detail/request_record.hpp"
#include "dispatcher/dispatcher_config.hpp"

namespace swarm::initiator::dispatcher {
namespace {

[[nodiscard]] std::uint64_t payload_hash(const nlohmann::json& payload) {
    const auto text = payload.dump();
    std::uint64_t hash = 1469598103934665603ULL;
    for (const auto value : text) {
        hash ^= static_cast<unsigned char>(value);
        hash *= 1099511628211ULL;
    }
    return hash;
}

[[nodiscard]] std::string events_url(const std::string& request_id) { return "/api/v1/chat/" + request_id + "/events"; }

}  // namespace

struct ChatDispatcher::Impl {
    Impl(EngineGateway& engine_gateway, ChatDispatcher::Clock current_clock)
        : engine(engine_gateway), clock(std::move(current_clock)) {
        if (!clock) {
            clock = [] { return std::chrono::steady_clock::now(); };
        }
    }

    EngineGateway& engine;
    ChatDispatcher::Clock clock;
    ModelStatus model;
    detail::RequestQueue waiting;
    std::unordered_map<types::RequestId, detail::RequestRecord, detail::RequestIdHash> records;
    std::unordered_map<std::string, types::RequestId> pages;
    std::optional<types::RequestId> active_id;
    std::optional<double> last_answer_tok_s;
    std::optional<types::ErrorCode> fatal_stop_code;
    DrainedCallback drain_callback;
    bool drain_pending = false;
    bool handling_overflow = false;
    std::uint64_t next_generation_epoch = 0;

    [[nodiscard]] detail::RequestRecord* find(const types::RequestId& id) {
        const auto it = records.find(id);
        return it == records.end() ? nullptr : &it->second;
    }

    [[nodiscard]] const detail::RequestRecord* find(const types::RequestId& id) const {
        const auto it = records.find(id);
        return it == records.end() ? nullptr : &it->second;
    }

    [[nodiscard]] bool is_current(const types::RequestId& id, std::uint64_t epoch) const {
        const auto* record = find(id);
        if (active_id != id || record == nullptr) {
            return false;
        }
        return record->generation_epoch == epoch || record->state == detail::RequestState::Cancelling;
    }

    bool emit(detail::RequestRecord& record, ChatEvent event) {
        if (record.sink) {
            if (!record.sink->send(event)) {
                // A failed send does not guarantee that the sink has closed its
                // transport (the contract only says false = overflow/disconnect).
                // Close it explicitly before dropping the reference: otherwise a
                // terminal event that fails to send would leave the SSE stream
                // open on the HTTP layer, because finish()/close_sink() would no
                // longer see a sink.
                record.sink->close();
                record.sink.reset();
                record.stream_closed = true;
                record.stream_lost = true;
                return false;
            }
            return true;
        }

        const auto bytes = event.event.size() + event.data.size();
        if (record.pending_events.size() >= kPreAttachMaxEvents || record.pending_bytes + bytes > kPreAttachMaxBytes) {
            record.buffer_overflow = true;
            return false;
        }
        record.pending_bytes += bytes;
        record.pending_events.push_back(std::move(event));
        return true;
    }

    void emit_accepted(detail::RequestRecord& record) {
        ++record.event_id;
        emit(record, accepted_event(record.event_id, record.request.id_text, record.attempt));
    }

    [[nodiscard]] types::QueueReason queue_reason() const {
        if (model.availability == ModelAvailability::Placing) {
            return types::QueueReason::Placing;
        }
        if (model.availability == ModelAvailability::RebuildPending ||
            model.availability == ModelAvailability::Draining || model.availability == ModelAvailability::NotStarted ||
            model.availability == ModelAvailability::Disbanding) {
            return types::QueueReason::Rebuild;
        }
        return types::QueueReason::Busy;
    }

    void emit_queued(detail::RequestRecord& record, std::size_t position) {
        const auto reason = queue_reason();
        if (record.last_position == position && record.last_queue_reason == reason) {
            return;
        }
        record.last_position = position;
        record.last_queue_reason = reason;
        ++record.event_id;
        emit(record, queued_event(record.event_id, position, reason));
    }

    void refresh_positions() {
        std::size_t position = 0;
        for (const auto& id : waiting.items()) {
            ++position;
            auto* record = find(id);
            if (record == nullptr || record->terminal) {
                continue;
            }
            emit_queued(*record, position);
        }
    }

    void refresh_waiting_events() {
        refresh_positions();
        drop_overflowed();
    }

    void close_sink(detail::RequestRecord& record) {
        if (record.sink) {
            record.sink->close();
            record.sink.reset();
            record.stream_closed = true;
        }
    }

    void finish(detail::RequestRecord& record, detail::RequestState state, std::chrono::steady_clock::time_point now) {
        record.state = state;
        record.terminal = true;
        record.terminal_at = now;
        record.request.payload = nlohmann::json{};
        record.payload.reset();
        if (record.request.page_id.has_value()) {
            const auto page = pages.find(*record.request.page_id);
            if (page != pages.end() && page->second == record.request.id) {
                pages.erase(page);
            }
        }
        close_sink(record);
    }

    void invoke_drained() {
        if (!drain_pending) {
            return;
        }
        auto callback = std::move(drain_callback);
        drain_callback = nullptr;
        drain_pending = false;
        if (callback) {
            callback();
        }
    }

    void release_active() {
        if (!active_id.has_value()) {
            return;
        }
        if (auto* record = find(*active_id); record != nullptr) {
            record->handle.reset();
        }
        active_id.reset();
        invoke_drained();
    }

    void release_cancelled_if_due() {
        if (!active_id.has_value()) {
            return;
        }
        auto* record = find(*active_id);
        if (record != nullptr && record->state == detail::RequestState::Cancelling &&
            clock() >= record->cancel_deadline) {
            release_active();
            pump();
        }
    }

    void abort_lost_stream(detail::RequestRecord& record) {
        if (record.terminal) {
            return;
        }
        if (record.state == detail::RequestState::Queued) {
            waiting.remove(record.request.id);
            finish(record, detail::RequestState::Cancelled, clock());
            refresh_waiting_events();
            return;
        }
        if (record.state == detail::RequestState::Starting || record.state == detail::RequestState::Active) {
            record.generation_epoch = ++next_generation_epoch;
            finish(record, detail::RequestState::Cancelling, clock());
            record.cancel_deadline = clock() + kCancelGrace;
            auto handle = std::move(record.handle);
            if (handle) {
                handle->cancel();
            }
            return;
        }
        if (record.state == detail::RequestState::Recovering) {
            finish(record, detail::RequestState::Failed, clock());
            release_active();
            pump();
        }
    }

    void drop_overflowed() {
        if (handling_overflow) {
            return;
        }
        handling_overflow = true;
        std::vector<types::RequestId> lost;
        for (const auto& [id, record] : records) {
            if ((record.buffer_overflow || record.stream_lost) && !record.terminal) {
                lost.push_back(id);
            }
        }
        for (const auto& id : lost) {
            auto* record = find(id);
            if (record == nullptr || record->terminal) {
                continue;
            }
            record->buffer_overflow = false;
            record->stream_lost = false;
            if (record->state == detail::RequestState::Queued) {
                waiting.remove(id);
                finish(*record, detail::RequestState::Cancelled, clock());
            } else {
                abort_lost_stream(*record);
            }
        }
        if (!lost.empty()) {
            refresh_positions();
        }
        handling_overflow = false;
    }

    void reject_waiting(types::ErrorCode code, const std::string& message) {
        while (!waiting.empty()) {
            const auto id = waiting.front();
            waiting.pop();
            auto* record = find(id);
            if (record == nullptr || record->terminal) {
                continue;
            }
            ++record->event_id;
            emit(*record, error_event(record->event_id, ErrorData{
                                                            .code = code,
                                                            .message = message,
                                                            .input_tokens = std::nullopt,
                                                            .limit = std::nullopt,
                                                        }));
            finish(*record, detail::RequestState::Failed, clock());
        }
        refresh_waiting_events();
    }

    void fail_active(detail::RequestRecord& record, types::ErrorCode code, std::string message) {
        record.generation_epoch = ++next_generation_epoch;
        ++record.event_id;
        emit(record, error_event(record.event_id, ErrorData{
                                                      .code = code,
                                                      .message = std::move(message),
                                                      .input_tokens = std::nullopt,
                                                      .limit = std::nullopt,
                                                  }));
        finish(record, detail::RequestState::Failed, clock());
        auto handle = std::move(record.handle);
        if (handle) {
            handle->cancel();
        }
        release_active();
    }

    void handle_started(EngineStartedInfo info) {
        auto* record = find(info.request_id);
        if (record == nullptr || active_id != info.request_id || record->state != detail::RequestState::Starting ||
            info.generation_epoch != record->generation_epoch) {
            return;
        }
        if (info.deployment_id != 0 && model.deployment_id != 0 && info.deployment_id != model.deployment_id) {
            fail_active(*record, types::ErrorCode::PlacementMismatch, "deployment mismatch");
            pump();
            return;
        }
        const auto deployment_id = info.deployment_id != 0 ? info.deployment_id : model.deployment_id;
        record->state = detail::RequestState::Active;
        record->deployment_id = deployment_id;
        ++record->event_id;
        if (!emit(*record, started_event(record->event_id, info.input_tokens, record->attempt, deployment_id))) {
            abort_lost_stream(*record);
        }
    }

    void handle_token(const types::RequestId& id, std::string_view text, std::uint64_t generation_epoch) {
        auto* record = find(id);
        if (record == nullptr || active_id != id || record->state != detail::RequestState::Active || text.empty() ||
            generation_epoch != record->generation_epoch) {
            return;
        }
        ++record->event_id;
        if (!emit(*record, token_event(record->event_id, text))) {
            abort_lost_stream(*record);
        }
    }

    void handle_done(const types::RequestId& id, GenerationDone done) {
        auto* record = find(id);
        if (record == nullptr || active_id != id) {
            return;
        }
        if (done.generation_epoch != record->generation_epoch) {
            if (record->state == detail::RequestState::Cancelling) {
                release_active();
                pump();
            }
            return;
        }
        if (record->state == detail::RequestState::Recovering) {
            return;
        }
        if (record->state == detail::RequestState::Cancelling) {
            release_active();
            pump();
            return;
        }
        if (record->terminal) {
            release_active();
            pump();
            return;
        }

        // The engine reports measured throughput. Only the matching deployment supplies a forecast.
        const auto forecast = record->deployment_id == model.deployment_id ? model.predicted_tok_s : 0.0;
        ++record->event_id;
        emit(*record, done_event(record->event_id, DoneData{
                                                       .reason = done.reason,
                                                       .output_tokens = done.output_tokens,
                                                       .context_tokens = done.context_tokens,
                                                       .predicted_tok_s = forecast,
                                                       .timings = std::move(done.timings),
                                                       .max_new_tokens_reached = done.max_new_tokens_reached,
                                                   }));
        last_answer_tok_s = done.predicted_tok_s;
        const auto state =
            done.reason == types::DoneReason::Stopped ? detail::RequestState::Stopped : detail::RequestState::Completed;
        finish(*record, state, clock());
        release_active();
        pump();
    }

    void handle_error(const types::RequestId& id, GenerationFailure failure) {
        auto* record = find(id);
        if (record == nullptr || active_id != id) {
            return;
        }
        if (failure.generation_epoch != record->generation_epoch) {
            if (record->state == detail::RequestState::Cancelling) {
                release_active();
                pump();
            }
            return;
        }
        if (record->state == detail::RequestState::Recovering) {
            return;
        }
        if (record->state == detail::RequestState::Cancelling) {
            release_active();
            pump();
            return;
        }
        if (record->terminal) {
            release_active();
            pump();
            return;
        }

        ++record->event_id;
        emit(*record, error_event(record->event_id, ErrorData{
                                                        .code = failure.code,
                                                        .message = std::move(failure.message),
                                                        .input_tokens = failure.input_tokens,
                                                        .limit = failure.limit,
                                                    }));
        finish(*record, detail::RequestState::Failed, clock());
        release_active();
        pump();
    }

    void start_generation(detail::RequestRecord& record, types::ErrorCode failure_code) {
        record.state = detail::RequestState::Starting;
        record.deployment_id = model.deployment_id;
        record.generation_epoch = ++next_generation_epoch;
        active_id = record.request.id;

        const auto id = record.request.id;
        const auto epoch = record.generation_epoch;
        const GenerationRequest request{
            .request_id = id,
            .payload = record.payload,
            .attempt = record.attempt,
            .deployment_id = model.deployment_id,
        };
        GenerationCallbacks callbacks{
            .on_started =
                [this, id, epoch](EngineStartedInfo info) {
                    info.generation_epoch = epoch;
                    if (is_current(id, epoch)) {
                        handle_started(info);
                    }
                },
            .on_token =
                [this, id, epoch](const std::string& text) {
                    if (is_current(id, epoch)) {
                        handle_token(id, text, epoch);
                    }
                },
            .on_done =
                [this, id, epoch](GenerationDone done) {
                    done.generation_epoch = epoch;
                    if (is_current(id, epoch)) {
                        handle_done(id, std::move(done));
                    }
                },
            .on_error =
                [this, id, epoch](GenerationFailure failure) {
                    failure.generation_epoch = epoch;
                    if (is_current(id, epoch)) {
                        handle_error(id, std::move(failure));
                    }
                },
        };

        auto handle = engine.start_generation(request, std::move(callbacks));
        if (!handle) {
            fail_active(record, failure_code, "engine did not start");
            return;
        }
        record.handle = std::move(handle);
    }

    void pump() {
        if (active_id.has_value()) {
            return;
        }

        while (model.availability == ModelAvailability::Ready && !waiting.empty()) {
            const auto id = waiting.front();
            waiting.pop();
            auto* record = find(id);
            if (record == nullptr || record->terminal) {
                continue;
            }

            refresh_waiting_events();
            start_generation(*record, types::ErrorCode::EngineCrashed);
            if (active_id.has_value()) {
                return;
            }
        }
    }

    void begin_rebuild(RebuildRequest request) {
        auto callback = std::move(request.on_drained);

        if (request.policy == RebuildPolicy::DrainActive) {
            if (auto* record = active_id.has_value() ? find(*active_id) : nullptr;
                record != nullptr && record->state == detail::RequestState::Recovering) {
                model.availability = ModelAvailability::RebuildPending;
                if (callback) {
                    callback();
                }
                refresh_waiting_events();
                return;
            }
            if (!active_id.has_value()) {
                model.availability = ModelAvailability::RebuildPending;
                if (drain_pending) {
                    invoke_drained();
                }
                if (callback) {
                    callback();
                }
                refresh_waiting_events();
                return;
            }
            model.availability = ModelAvailability::Draining;
            if (drain_pending) {
                auto previous = std::move(drain_callback);
                drain_callback = [previous = std::move(previous), next = std::move(callback)]() mutable {
                    if (previous) {
                        previous();
                    }
                    if (next) {
                        next();
                    }
                };
            } else {
                drain_pending = true;
                drain_callback = std::move(callback);
            }
            refresh_waiting_events();
            return;
        }

        model.availability = ModelAvailability::RebuildPending;
        broadcast_notice(Notice{
            .code = request.notice,
            .progress_pct = std::nullopt,
            .eta_ms = std::nullopt,
        });
        auto* record = active_id.has_value() ? find(*active_id) : nullptr;
        if (record != nullptr && !record->terminal && record->state == detail::RequestState::Recovering) {
            if (record->attempt >= types::kMaxAttempt) {
                fail_active(*record, types::ErrorCode::RecoveryFailed, "recovery failed");
                reject_waiting(types::ErrorCode::RecoveryFailed, "recovery failed");
                fatal_stop_code = types::ErrorCode::RecoveryFailed;
                model.availability = ModelAvailability::NotStarted;
            }
            if (callback) {
                callback();
            }
            refresh_waiting_events();
            return;
        }
        if (record != nullptr && !record->terminal) {
            if (record->attempt >= types::kMaxAttempt) {
                fail_active(*record, types::ErrorCode::RecoveryFailed, "recovery failed");
                reject_waiting(types::ErrorCode::RecoveryFailed, "recovery failed");
                fatal_stop_code = types::ErrorCode::RecoveryFailed;
                model.availability = ModelAvailability::NotStarted;
                if (callback) {
                    callback();
                }
                return;
            }
            record->generation_epoch = ++next_generation_epoch;
            record->state = detail::RequestState::Recovering;
            auto handle = std::move(record->handle);
            if (handle) {
                handle->cancel();
            }
        }
        if (callback) {
            callback();
        }
        refresh_waiting_events();
    }

    void on_rebuild_ready(types::DeploymentId deployment_id, double predicted_tok_s) {
        if (fatal_stop_code.has_value() || model.availability == ModelAvailability::Disbanding) {
            return;
        }
        if (model.deployment_id != 0 && deployment_id <= model.deployment_id) {
            return;
        }
        if (active_id.has_value()) {
            const auto* record = find(*active_id);
            if (record != nullptr && !record->terminal && record->state != detail::RequestState::Recovering) {
                return;
            }
        }

        fatal_stop_code.reset();
        model = ModelStatus{
            .availability = ModelAvailability::Ready,
            .deployment_id = deployment_id,
            .predicted_tok_s = predicted_tok_s,
        };
        if (drain_pending) {
            invoke_drained();
        }

        if (active_id.has_value()) {
            if (auto* record = find(*active_id);
                record != nullptr && record->state == detail::RequestState::Recovering) {
                ++record->event_id;
                emit(*record, reset_event(record->event_id, deployment_id));
                if (record->stream_lost || record->buffer_overflow) {
                    abort_lost_stream(*record);
                    return;
                }
                record->attempt = types::kMaxAttempt;
                start_generation(*record, types::ErrorCode::RecoveryFailed);
                if (!active_id.has_value()) {
                    fatal_stop_code = types::ErrorCode::RecoveryFailed;
                    model.availability = ModelAvailability::NotStarted;
                    reject_waiting(types::ErrorCode::RecoveryFailed, "recovery failed");
                }
            }
        } else {
            pump();
        }
        refresh_waiting_events();
    }

    void on_rebuild_failed(types::ErrorCode code, const std::string& message) {
        if (code != types::ErrorCode::InsufficientMemory) {
            code = types::ErrorCode::RecoveryFailed;
        }
        stop_all(code, message);
    }

    void broadcast_notice(const Notice& notice) {
        for (auto& [id, record] : records) {
            static_cast<void>(id);
            if (record.terminal) {
                continue;
            }
            ++record.event_id;
            emit(record, notice_event(record.event_id, NoticeData{
                                                           .code = notice.code,
                                                           .progress_pct = notice.progress_pct,
                                                           .eta_ms = notice.eta_ms,
                                                       }));
        }
        drop_overflowed();
    }

    void stop_all(types::ErrorCode code, const std::string& message) {
        fatal_stop_code = code;
        reject_waiting(code, message);

        if (active_id.has_value()) {
            if (auto* record = find(*active_id); record != nullptr) {
                if (!record->terminal) {
                    record->generation_epoch = ++next_generation_epoch;
                    ++record->event_id;
                    emit(*record, error_event(record->event_id, ErrorData{
                                                                    .code = code,
                                                                    .message = message,
                                                                    .input_tokens = std::nullopt,
                                                                    .limit = std::nullopt,
                                                                }));
                    finish(*record, detail::RequestState::Failed, clock());
                    auto handle = std::move(record->handle);
                    if (handle) {
                        handle->cancel();
                    }
                } else {
                    record->handle.reset();
                }
            }
            active_id.reset();
        }

        drain_pending = false;
        drain_callback = nullptr;
        model.availability =
            code == types::ErrorCode::Disbanded ? ModelAvailability::Disbanding : ModelAvailability::NotStarted;
        refresh_waiting_events();
    }

    [[nodiscard]] std::optional<std::size_t> queue_position(const types::RequestId& id) const {
        std::size_t position = 0;
        for (const auto& candidate : waiting.items()) {
            ++position;
            if (candidate == id) {
                return position;
            }
        }
        return std::nullopt;
    }
};

ChatDispatcher::ChatDispatcher(EngineGateway& engine, Clock clock)
    : impl_(std::make_unique<Impl>(engine, std::move(clock))) {}

ChatDispatcher::~ChatDispatcher() = default;

SubmitResult ChatDispatcher::submit(ChatRequest request) {
    SubmitResult result;
    result.request_id = request.id;
    result.request_id_text = request.id_text;

    if (request.id_text.empty() || !request.payload.is_object()) {
        result.status = SubmitStatus::ProtocolError;
        return result;
    }

    impl_->release_cancelled_if_due();
    const auto now = impl_->clock();
    const auto hash = payload_hash(request.payload);

    if (const auto existing = impl_->records.find(request.id); existing != impl_->records.end()) {
        auto& record = existing->second;
        if (!record.terminal || now - record.terminal_at < kIdempotencyTtl || impl_->active_id == request.id) {
            if (record.payload_hash != hash) {
                result.status = SubmitStatus::ProtocolError;
                return result;
            }
            result.status = SubmitStatus::Duplicate;
            result.request_id_text = record.request.id_text;
            result.attempt = record.attempt;
            result.events_url = events_url(record.request.id_text);
            return result;
        }
        if (record.request.page_id.has_value()) {
            impl_->pages.erase(*record.request.page_id);
        }
        impl_->records.erase(existing);
    }

    if (request.page_id.has_value()) {
        const auto page = impl_->pages.find(*request.page_id);
        if (page != impl_->pages.end()) {
            const auto existing = impl_->records.find(page->second);
            if (existing != impl_->records.end() && !existing->second.terminal) {
                result.status = SubmitStatus::PageBusy;
                return result;
            }
            impl_->pages.erase(page);
        }
    }

    if (impl_->fatal_stop_code == types::ErrorCode::Disbanded ||
        impl_->model.availability == ModelAvailability::Disbanding) {
        result.status = SubmitStatus::Disbanded;
        return result;
    }
    if (impl_->fatal_stop_code.has_value() || impl_->model.availability == ModelAvailability::NotStarted) {
        result.status = SubmitStatus::ModelNotStarted;
        return result;
    }
    if (impl_->waiting.size() >= kMaxWaiting) {
        result.status = SubmitStatus::QueueFull;
        return result;
    }

    detail::RequestRecord record{std::move(request), hash};
    const auto id = record.request.id;
    const auto id_text = record.request.id_text;
    if (record.request.page_id.has_value()) {
        impl_->pages.emplace(*record.request.page_id, id);
    }
    auto [it, inserted] = impl_->records.emplace(id, std::move(record));
    if (!inserted) {
        result.status = SubmitStatus::ProtocolError;
        return result;
    }

    impl_->emit_accepted(it->second);
    impl_->waiting.push(id);
    if (impl_->model.availability == ModelAvailability::Ready && !impl_->active_id.has_value()) {
        impl_->pump();
    } else {
        impl_->emit_queued(it->second, impl_->waiting.size());
    }
    impl_->refresh_waiting_events();

    result.status = SubmitStatus::Accepted;
    result.request_id_text = id_text;
    result.attempt = it->second.attempt;
    result.events_url = events_url(id_text);
    if (it->second.state == detail::RequestState::Queued) {
        result.queue_position = impl_->queue_position(id);
    }
    return result;
}

AttachStatus ChatDispatcher::attach_status(types::RequestId id) const {
    const auto* record = impl_->find(id);
    if (record == nullptr) {
        return AttachStatus::UnknownRequest;
    }
    if (record->stream_attached) {
        return record->stream_closed ? AttachStatus::Finished : AttachStatus::AlreadyAttached;
    }
    return AttachStatus::Ok;
}

AttachStatus ChatDispatcher::attach(types::RequestId id, std::shared_ptr<ChatEventSink> sink,
                                    std::uint64_t attach_epoch) {
    auto* record = impl_->find(id);
    if (record == nullptr) {
        return AttachStatus::UnknownRequest;
    }
    if (!sink) {
        return AttachStatus::UnknownRequest;
    }
    if (record->stream_attached) {
        return record->stream_closed ? AttachStatus::Finished : AttachStatus::AlreadyAttached;
    }

    record->sink = std::move(sink);
    record->attach_epoch = attach_epoch;
    record->stream_attached = true;

    for (const auto& event : record->pending_events) {
        if (!record->sink->send(event)) {
            record->sink->close();
            record->sink.reset();
            record->stream_closed = true;
            record->buffer_overflow = false;
            if (!record->terminal) {
                impl_->abort_lost_stream(*record);
            }
            return AttachStatus::Finished;
        }
    }
    record->pending_events.clear();
    record->pending_bytes = 0;

    if (record->terminal) {
        impl_->close_sink(*record);
    }
    return AttachStatus::Ok;
}

CancelStatus ChatDispatcher::cancel(types::RequestId id) {
    impl_->release_cancelled_if_due();
    auto* record = impl_->find(id);
    if (record == nullptr) {
        return CancelStatus::UnknownRequest;
    }
    if (record->terminal) {
        return CancelStatus::AlreadyTerminal;
    }

    if (record->state == detail::RequestState::Recovering) {
        ++record->event_id;
        impl_->emit(*record, error_event(record->event_id, ErrorData{
                                                               .code = types::ErrorCode::Cancelled,
                                                               .message = "Запрос отменён",
                                                               .input_tokens = std::nullopt,
                                                               .limit = std::nullopt,
                                                           }));
        impl_->finish(*record, detail::RequestState::Cancelled, impl_->clock());
        impl_->release_active();
        impl_->pump();
        return CancelStatus::Recovering;
    }

    if (record->state == detail::RequestState::Queued) {
        impl_->waiting.remove(id);
        ++record->event_id;
        impl_->emit(*record, error_event(record->event_id, ErrorData{
                                                               .code = types::ErrorCode::Cancelled,
                                                               .message = "Запрос отменён",
                                                               .input_tokens = std::nullopt,
                                                               .limit = std::nullopt,
                                                           }));
        impl_->finish(*record, detail::RequestState::Cancelled, impl_->clock());
        impl_->refresh_waiting_events();
        return CancelStatus::CancelledWaiting;
    }

    if (record->state == detail::RequestState::Starting || record->state == detail::RequestState::Active) {
        record->generation_epoch = ++impl_->next_generation_epoch;
        ++record->event_id;
        impl_->emit(*record, done_event(record->event_id, DoneData{
                                                              .reason = types::DoneReason::Stopped,
                                                              .timings = std::nullopt,
                                                          }));
        impl_->finish(*record, detail::RequestState::Cancelling, impl_->clock());
        record->cancel_deadline = impl_->clock() + kCancelGrace;
        auto handle = std::move(record->handle);
        if (handle) {
            handle->cancel();
        }
        return CancelStatus::CancelledActive;
    }

    return CancelStatus::AlreadyTerminal;
}

DispatcherSnapshot ChatDispatcher::snapshot() const {
    DispatcherSnapshot result;
    result.model = impl_->model;
    result.waiting = impl_->waiting.size();
    result.active = impl_->active_id.has_value() ? 1U : 0U;
    result.last_answer_tok_s = impl_->last_answer_tok_s;
    if (impl_->active_id.has_value()) {
        if (const auto* record = impl_->find(*impl_->active_id); record != nullptr) {
            result.active_deployment_id = record->deployment_id;
        }
    }
    return result;
}

void ChatDispatcher::set_model_status(ModelStatus status) {
    if (impl_->fatal_stop_code.has_value() && status.availability == ModelAvailability::Ready) {
        return;
    }
    if (status.availability == ModelAvailability::Placing) {
        impl_->fatal_stop_code.reset();
    }
    impl_->model = status;
    if (status.availability == ModelAvailability::Ready) {
        impl_->pump();
    }
    impl_->refresh_waiting_events();
}

void ChatDispatcher::begin_rebuild(RebuildRequest request) { impl_->begin_rebuild(std::move(request)); }

void ChatDispatcher::on_rebuild_ready(types::DeploymentId deployment_id, double predicted_tok_s) {
    impl_->on_rebuild_ready(deployment_id, predicted_tok_s);
}

void ChatDispatcher::on_rebuild_failed(types::ErrorCode code, const std::string& message) {
    impl_->on_rebuild_failed(code, message);
}

void ChatDispatcher::broadcast_notice(const Notice& notice) { impl_->broadcast_notice(notice); }

void ChatDispatcher::stop_all(const StopRequest& request) { impl_->stop_all(request.code, request.message); }

void ChatDispatcher::on_engine_started(EngineStartedInfo info) { impl_->handle_started(info); }

void ChatDispatcher::on_engine_token(types::RequestId id, std::string_view text, std::uint64_t generation_epoch) {
    impl_->handle_token(id, text, generation_epoch);
}

void ChatDispatcher::on_engine_done(types::RequestId id, GenerationDone done) {
    impl_->handle_done(id, std::move(done));
}

void ChatDispatcher::on_engine_error(types::RequestId id, GenerationFailure failure) {
    impl_->handle_error(id, std::move(failure));
}

void ChatDispatcher::on_stream_disconnected(types::RequestId id, std::uint64_t attach_epoch) {
    auto* record = impl_->find(id);
    if (record == nullptr || !record->stream_attached || record->attach_epoch != attach_epoch || record->terminal) {
        return;
    }

    record->sink.reset();
    record->stream_closed = true;

    if (record->state == detail::RequestState::Queued) {
        impl_->waiting.remove(id);
        impl_->finish(*record, detail::RequestState::Cancelled, impl_->clock());
        impl_->refresh_waiting_events();
        return;
    }

    if (record->state == detail::RequestState::Recovering) {
        impl_->finish(*record, detail::RequestState::Cancelled, impl_->clock());
        impl_->release_active();
        return;
    }

    if (record->state == detail::RequestState::Starting || record->state == detail::RequestState::Active) {
        record->generation_epoch = ++impl_->next_generation_epoch;
        impl_->finish(*record, detail::RequestState::Cancelling, impl_->clock());
        record->cancel_deadline = impl_->clock() + kCancelGrace;
        auto handle = std::move(record->handle);
        if (handle) {
            handle->cancel();
        }
    }
}

void ChatDispatcher::on_tick(std::chrono::steady_clock::time_point now) {
    for (auto it = impl_->records.begin(); it != impl_->records.end();) {
        const bool active = impl_->active_id == it->first;
        if (it->second.terminal && !active && now - it->second.terminal_at >= kIdempotencyTtl) {
            it = impl_->records.erase(it);
            continue;
        }
        ++it;
    }

    if (impl_->active_id.has_value()) {
        if (auto* record = impl_->find(*impl_->active_id);
            record != nullptr && record->state == detail::RequestState::Cancelling && now >= record->cancel_deadline) {
            impl_->release_active();
        }
    }
    impl_->pump();
}

}  // namespace swarm::initiator::dispatcher
