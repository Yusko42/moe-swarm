# Модуль `swarm::initiator::dispatcher`

## Ответственность

Модуль владеет очередью чат-запросов и их жизненным циклом на инициаторе:
FIFO **16 ожидающих + 1 активный**, идемпотентность по `request_id` (TTL 10 минут),
`page_busy`, отмена ожидающего/активного запроса, SSE-события и один повтор
`attempt = 2` после потери узла.

## Контракт

### Заголовки

Публичные заголовки находятся в `include/dispatcher/`, реализации — в `src/`.
Подключаются как `#include "dispatcher/<header>.hpp"`.

| Заголовок | Назначение |
|---|---|
| `dispatcher/dispatcher_config.hpp` | Константы: лимит очереди, TTL, grace-период отмены, лимиты буфера до подключения SSE, `Retry-After`. |
| `dispatcher/uuid.hpp` | `parse_uuid`, `format_uuid` — каноническая форма UUID (36 символов). |
| `dispatcher/chat_request.hpp` | `ChatRequest`, `ParseStatus`, `ParseResult`, `parse_chat_request`. |
| `dispatcher/chat_event.hpp` | `ChatEvent`, `ChatEventSink`, данные событий и фабрики событий. |
| `dispatcher/engine_gateway.hpp` | `EngineGateway`, `GenerationHandle`, `GenerationRequest`, `GenerationDone`, `GenerationFailure`, колбэки. |
| `dispatcher/chat_dispatcher.hpp` | `ChatDispatcher`, `SubmitResult`, `AttachStatus`, `CancelStatus`, `ModelStatus`, `DispatcherSnapshot`, `RebuildRequest`, `Notice`, `StopRequest`. |
| `dispatcher/sse_chat_sink.hpp` | `SseChatSink` — мост `ChatEvent` → `net::SseStream`. |
| `dispatcher/detail/request_record.hpp` | Внутренняя запись запроса: состояние, попытка, буфер событий, sink, handle движка, дедлайны. |
| `dispatcher/detail/request_queue.hpp` | Внутренняя FIFO-очередь идентификаторов запросов. |

### Типы

| Тип | Описание |
|---|---|
| `ChatRequest` | `RequestId`, канонический `id_text`, опциональный `page_id`, исходный JSON `payload`. |
| `ParseStatus` | `ok`, `invalid_json`, `missing_request_id`, `invalid_request_id`, `invalid_page_id`, `empty_messages`, `invalid_messages`, `invalid_max_new_tokens`, `invalid_params`. |
| `ChatEvent` | `id`, имя события, JSON-строка `data`. |
| `ChatEventSink` | `send(const ChatEvent&) -> bool`, `close()`. `false` означает переполнение/обрыв. |
| `NoticeData`, `DoneData`, `ErrorData` | Типизированные полезные данные соответствующих событий. |
| `ModelAvailability`, `ModelStatus` | Доступность модели: `not_started`, `placing`, `ready`, `rebuild_pending`, `draining`, `disbanding`; `deployment_id` и прогноз. |
| `SubmitResult` | Статус приёма, `request_id`, текущая попытка, `events_url`, позиция в очереди. |
| `DispatcherSnapshot` | Состояние модели, число ожидающих, активный слот, последняя скорость, активный `deployment_id`. |
| `EngineGateway` | Интерфейс запуска генерации и оценки контекста; движок не входит в модуль. |
| `RebuildRequest`, `RebuildPolicy` | Политика перестройки, callback `on_drained` и код `notice` (по умолчанию `node_lost`). |
| `Notice`, `StopRequest` | Системное уведомление и остановка всех запросов с кодом ошибки. |

### Функции

```cpp
// Разбор тела POST /api/v1/chat. payload сохраняется без переписывания.
ParseResult parse_chat_request(std::string_view body);

// UUID: только каноническая форма 8-4-4-4-12; регистр hex-цифр любой.
std::optional<types::Uuid> parse_uuid(std::string_view text);
std::string format_uuid(const types::Uuid& id);

// Фабрики событий: id назначает вызывающий (монотонный в рамках request_id).
ChatEvent accepted_event(std::uint64_t id, std::string_view request_id, types::Attempt attempt);
ChatEvent queued_event(std::uint64_t id, std::size_t position, types::QueueReason reason);
ChatEvent started_event(std::uint64_t id, types::ContextTokens input_tokens, types::Attempt attempt,
                        types::DeploymentId deployment_id);
ChatEvent token_event(std::uint64_t id, std::string_view text);
ChatEvent notice_event(std::uint64_t id, const NoticeData& data);
ChatEvent reset_event(std::uint64_t id, types::DeploymentId deployment_id);
ChatEvent done_event(std::uint64_t id, const DoneData& data);
ChatEvent error_event(std::uint64_t id, const ErrorData& data);

// Ядро очереди и активного слота. Все методы вызываются из одного потока
// (цикла событий), без мьютексов.
SubmitResult submit(ChatRequest request);
AttachStatus attach_status(types::RequestId id) const;
AttachStatus attach(types::RequestId id, std::shared_ptr<ChatEventSink> sink, std::uint64_t attach_epoch);
CancelStatus cancel(types::RequestId id);
DispatcherSnapshot snapshot() const;
void set_model_status(ModelStatus status);
void begin_rebuild(RebuildRequest request);
void on_rebuild_ready(types::DeploymentId deployment_id, double predicted_tok_s);
void on_rebuild_failed(types::ErrorCode code, const std::string& message);
void broadcast_notice(const Notice& notice);
void stop_all(const StopRequest& request);
void on_engine_started(EngineStartedInfo info);
void on_engine_token(types::RequestId id, std::string_view text, std::uint64_t generation_epoch);
void on_engine_done(types::RequestId id, GenerationDone done);
void on_engine_error(types::RequestId id, GenerationFailure failure);
void on_stream_disconnected(types::RequestId id, std::uint64_t attach_epoch);
void on_tick(std::chrono::steady_clock::time_point now);
```

### Правила диспетчера

- `attach_status()` — read-only проверка доступности потока без привязки sink:
  `UnknownRequest` для отсутствующей записи, `AlreadyAttached` для открытого
  потока, `Finished` для закрытого, `Ok` для ещё не подключённого (включая
  терминальный запрос с буферизованными событиями).
- FIFO: новый запрос стартует сразу только при `Ready` и свободном слоте,
  иначе получает `queued` с причиной `busy`, `placing` или `rebuild`.
- `request_id` уникален в пределах TTL: повтор с тем же телом возвращает `Duplicate`,
  повтор с другим телом — `ProtocolError`.
- `page_busy`: на страницу допускается один нетерминальный запрос.
- `queue_full` — при 16 ожидающих; активный слот в лимит не входит.
- Проверка контекста и `too_long` выполняются движком до `started`.
- `deployment_id` в `started` сверяется только если известны оба значения
  (движок и модель вернули не `0`); `0` от движка означает «не сообщён» и не
  является `placement_mismatch`. В событие `started` в этом случае попадает
  `deployment_id` модели.
- Отмена ожидающего удаляет его из очереди; отмена активного отправляет
  `done stopped`, отменяет handle движка и удерживает слот не более 2 секунд.
- Поздние колбэки движка после отмены или завершения игнорируются по
  `generation_epoch`; публичные `on_engine_*` требуют актуальный epoch.
- `DrainActive` дожидается текущего ответа, затем вызывает `on_drained`;
  повторные вызовы объединяются, очередь сохраняется.
- `RestartActive` отправляет `notice{node_lost}`, переводит активный запрос в
  `Recovering`, сохраняет исходный `payload` и после `on_rebuild_ready`
  отправляет `reset` и повторяет с `attempt = 2`.
- Повторная потеря на `attempt = 2` завершается `recovery_failed`.
- `on_rebuild_ready` не принимает `deployment_id <=` текущего и не оживляет
  модель после `Disbanding`/`stop_all`.
- `stop_all` отклоняет очередь и активный запрос с указанным кодом.
- Терминальные записи хранятся 10 минут для идемпотентности; `payload`
  освобождается, `payload_hash` сохраняется.
- `GenerationRequest::payload` передаётся как `shared_ptr<const json>`; движок
  может хранить его после возврата из `start_generation`.
- События до `attach` буферизуются (1024 события / 128 КиБ); переполнение
  или `send() == false` у живого sink считаются потерей клиента и отменяют запрос.
  При `send() == false` dispatcher явно вызывает `ChatEventSink::close()` до
  сброса sink, поэтому транспорт закрывается и для терминального события, которое
  не удалось отправить.
- После `stop_all` поздний `set_model_status(Ready)` не снимает `fatal_stop_code`;
  новый запуск выполняется через `Placing`.
- `on_tick()` должен вызываться не реже одного раза в 2 секунды; `submit()` и
  `cancel()` также освобождают истёкший cancel-слот. `snapshot()` — только чтение.
- `snapshot()` не содержит текста диалога.

### Правила разбора `POST /api/v1/chat`

- тело — JSON-объект;
- `request_id` обязателен, строка, канонический UUID v4;
- `page_id` опционален: строка длиной 1–64 символа без управляющих символов;
- `messages` обязателен, непустой массив объектов; поля сообщений не переписываются;
- `max_new_tokens` опционален: целое `1…8192`;
- `params` опционален, если присутствует — объект;
- неизвестные поля сохраняются в `payload`.

### События SSE

| Событие | `data` |
|---|---|
| `accepted` | `{"request_id","attempt"}` |
| `queued` | `{"position","reason"}` |
| `started` | `{"input_tokens","attempt","deployment_id"}` |
| `token` | `{"text"}` |
| `notice` | `{"code"}`, опционально `progress_pct`, `eta_ms` |
| `reset` | `{"attempt":2,"deployment_id"}` |
| `done` | `{"reason","output_tokens","context_tokens","predicted_tok_s"}`, опционально `timings` и `max_new_tokens_reached` |
| `error` | `{"code","message"}`, опционально `input_tokens`, `limit` |

Поле `done.reason` сохраняет три значения. При `eos` диалог можно продолжить.
Если генерация остановилась по заданному `max_new_tokens` и в окне осталось место,
сервер дополнительно передаёт `max_new_tokens_reached: true`. При обычном
завершении это поле отсутствует. При одновременном достижении обоих пределов
приоритет у `context_limit`. Только в этом случае или при другом исчерпании
контекста чат предлагает новый диалог. Значение `stopped` означает остановку
по команде пользователя.

### Ошибки

| Ситуация | `ParseStatus` | HTTP-реакция (на уровне HTTP-адаптера) |
|---|---|---|
| Битый JSON или не объект | `InvalidJson` | `400 protocol_error` |
| Нет `request_id` | `MissingRequestId` | `400 protocol_error` |
| `request_id` не UUID | `InvalidRequestId` | `400 protocol_error` |
| Некорректный `page_id` | `InvalidPageId` | `400 protocol_error` |
| Нет `messages` или массив пуст | `EmptyMessages` | `400 protocol_error` |
| `messages` не массив объектов | `InvalidMessages` | `400 protocol_error` |
| `max_new_tokens` вне `1…8192` | `InvalidMaxNewTokens` | `400 protocol_error` |
| `params` не объект | `InvalidParams` | `400 protocol_error` |

### Зависимости

| Зависимость | Назначение |
|---|---|
| `swarm::types` | `Uuid`, `RequestId`, `Attempt`, `DeploymentId`, `ContextTokens`, `QueueReason`, `DoneReason`, `NoticeCode`, `ErrorCode`. |
| `nlohmann_json` | Разбор запроса и сериализация событий. |
| `swarm::net` | `net::SseStream` в `SseChatSink`; ядро dispatcher от него не зависит. |

`chat_request`, `chat_event`, `chat_dispatcher`, `engine_gateway` и
`dispatcher_config` не включают `boost/asio` и `swarm::net`.

### Инварианты

- `ChatRequest::payload` — исходный JSON-объект; повторная генерация использует его без пересборки.
- `id_text` всегда каноническая lowercase-форма UUID.
- `messages` непустой массив объектов.
- `max_new_tokens`, если задан, находится в диапазоне `1…8192`.
- Имя события — одно из фиксированных значений `event_names`.
- `data` события — валидный JSON-объект; текст пользователя экранируется `nlohmann::json`.
- `ChatEventSink` не знает про `swarm::net`; SSE-адаптер реализует его отдельно.
- `reset` всегда содержит `attempt = 2`.
- `waiting <= 16`, `active <= 1`; запрос не может одновременно быть в очереди и активным.
- `attempt` принимает значения `1` или `2`: `1` — первая попытка, `2` — повтор
  после перестройки.
- Событие `accepted` создаётся первым; `id` монотонно растёт в рамках запроса.
- После терминального события новые события по запросу не создаются.

### Тесты

- `tests/unit/initiator/dispatcher/chat-request-test.cpp` — JSON, UUID, `page_id`,
  `messages`, `max_new_tokens`, `params`, сохранение `payload`.
- `tests/unit/initiator/dispatcher/chat-event-test.cpp` — имена событий, JSON-полезная
  нагрузка, экранирование текста, опциональные поля, `reset`/`error`.
- `tests/unit/initiator/dispatcher/dispatcher-queue-test.cpp` — 16+1, позиции,
  причины `queued`, `page_busy`, `snapshot`.
- `tests/unit/initiator/dispatcher/dispatcher-idempotency-test.cpp` — дубликаты,
  конфликт тела, TTL, отсутствие TTL для активных/ожидающих.
- `tests/unit/initiator/dispatcher/dispatcher-generation-test.cpp` — `started`,
  `token`, `done`, `too_long`, ошибки движка, `last_answer_tok_s`.
- `tests/unit/initiator/dispatcher/dispatcher-cancel-test.cpp` — отмена в очереди
  и активного, grace-период, поздние колбэки.
- `tests/unit/initiator/dispatcher/dispatcher-recovery-test.cpp` — `DrainActive`,
  `RestartActive`, `attempt = 2`, `recovery_failed`, `stop_all`.
- `tests/unit/initiator/dispatcher/dispatcher-events-test.cpp` — attach после
  терминального события, повторный attach, переполнение буфера, disconnect.

CMake-цель: `swarm_dispatcher`, алиас `swarm::dispatcher`.
