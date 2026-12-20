# Модуль `swarm::initiator::http`

## Ответственность

HTTP-фасад инициатора на одном порту (по умолчанию 1042). Модуль регистрирует
маршруты поверх `swarm::net::HttpServer`, публикует события HTTP-запросов в
`EventLoop` и возвращает ответы через `HttpResponse` с произвольными
заголовками. Доменная логика выполняется на io-потоке через `EventLoop` и
backend-интерфейсы (`AgentBackend`, `ChatBackend`, `StateProvider`,
`ContextEstimator`).

Реализованный объём:

- маршруты агента — `POST /agent/v1/join`, `/heartbeat`, `/leave`;
- маршруты клиентского API — `GET /api/v1/state`, `POST /api/v1/chat`,
  `POST /api/v1/chat/{request_id}/cancel`, `POST /api/v1/context/estimate`,
  `GET /api/v1/chat/{request_id}/events` (SSE);
- адаптеры существующих модулей: `RegistryAgentBackend` поверх `NodeRegistry`,
  `DispatcherChatBackend` поверх `ChatDispatcher`, `EngineContextEstimator`
  поверх `EngineGateway`;
- заглушки (`StubAgentBackend`, `StubChatBackend`, `StubStateProvider`,
  `StubContextEstimator`) для автономного запуска и тестов;
- раздача статики UI с безопасным разрешением путей, MIME, кэш-заголовками и
  ограничением размера файла.

Модуль `auth` не используется: токен агента фиктивный (`stub-token`), заголовок
`Authorization` разбирается как часть протокола, но не проверяется.

## Контракт

### Заголовки

| Заголовок | Описание |
|---|---|
| `http/http_server.hpp` | `HttpServer` (pimpl), `StaticOptions`, `bind()`/`address()`/`port()`. |
| `http/http_application.hpp` | `make_event_dispatcher(HttpDependencies)` — диспетчер событий `EventLoop`. |
| `http/backend.hpp` | Интерфейсы `AgentBackend`, `ChatBackend`, `StateProvider`, `ContextEstimator`, `HttpDependencies` и DTO протоколов/состояния. |
| `http/registry_backend.hpp` | `RegistryAgentBackend` и `RegistryStateProvider` поверх существующего `NodeRegistry`. |
| `http/dispatcher_backend.hpp` | `DispatcherChatBackend` и `EngineContextEstimator` поверх `ChatDispatcher`/`EngineGateway`. |
| `http/stubs.hpp` | Заглушки backend'ов (`StubAgentBackend`, `StubChatBackend`, `StubStateProvider`, `StubContextEstimator`) и `make_default_dependencies()`. |
| `http/agent_protocol.hpp` | Разбор, валидация и сериализация сообщений агента (`join`/`heartbeat`/`leave`). |
| `http/chat_protocol.hpp` | Общие JSON-ответы/ошибки и проверка `Content-Type` для клиентского API. |
| `http/state_json.hpp` | Сериализация `StateSnapshot` в JSON `/api/v1/state`. |
| `http/static_files.hpp` | `StaticFiles` (корень, безопасное разрешение путей, MIME) и `default_ui_options()`. |

CMake-цель: `swarm_http`, алиас `swarm::http`. Публичные include-пути:
`http/...` и корень `src/initiator` (для `loop/event.hpp`,
`registry/...`, `dispatcher/...`). Публичные заголовки не включают
`<boost/beast/...>`.

### События (`src/initiator/loop/event.hpp`)

HTTP-слой использует события `Event`:

| Событие | Поля | Назначение |
|---|---|---|
| `HttpAgentJoinRequest` | `body`, `protocol_version`, `content_type`, `reply` | `POST /agent/v1/join` |
| `HttpAgentHeartbeatRequest` | `body`, `authorization`, `protocol_version`, `content_type`, `reply` | `POST /agent/v1/heartbeat` |
| `HttpAgentLeaveRequest` | `body`, `protocol_version`, `content_type`, `reply` | `POST /agent/v1/leave` |
| `HttpGetStateRequest` | `reply` | `GET /api/v1/state` |
| `HttpChatSubmitRequest` | `body`, `reply` | `POST /api/v1/chat` |
| `HttpChatCancelRequest` | `request_id_text`, `reply` | `POST /api/v1/chat/{id}/cancel` |
| `HttpContextEstimateRequest` | `body`, `reply` | `POST /api/v1/context/estimate` |
| `HttpChatEventsPrecheckRequest` | `request_id_text`, `reply` | проверка статуса до старта SSE |
| `HttpChatAttachRequest` | `request_id_text`, `sink`, `attach_epoch`, `reply` | подключение SSE-потока |
| `HttpChatStreamDisconnected` | `request_id_text`, `attach_epoch` | обрыв SSE-потока |

`HttpResponse` содержит `status`, `content_type`, `headers` (`vector<pair<string,string>>`)
и `body`. Обработчик маршрута создаёт событие, вызывает `EventLoop::post` и
ждёт `reply` через `steady_timer` (`DispatchWaiter`) с тайм-аутом 3 с; по
тайм-ауту клиент получает `503 {"error":{"code":"cancelled"}}`. Если
`EventLoop::stop()` вызван до ответа, соединение закрывается при остановке
`HttpServer` (штатный `503` требует graceful shutdown сервера до остановки
loop).

### Типы и backend-интерфейсы

| Тип | Описание |
|---|---|
| `HttpServer` | Владеет `net::HttpServer`, rate limiter'ами, `StaticFiles` и корутинами маршрутов. Конструктор `HttpServer(EventLoop&, int port, StaticOptions = {}, std::string bind_host = {})`; `bind_host` явно задаёт адрес привязки (по умолчанию LAN-IP, для `port == 0` — `127.0.0.1`); `bind()` — единственная точка входа; `address()` — фактический адрес привязки, `port()` — фактический порт. `EventLoop` обязан пережить `HttpServer` и активные сессии. |
| `HttpDependencies` | `shared_ptr` на `AgentBackend`, `ChatBackend`, `StateProvider`, `ContextEstimator`. `make_default_dependencies()` заполняет их заглушками. |
| `AgentBackend` | `join`, `heartbeat`, `leave`; `nullopt` у heartbeat/leave означает неизвестный узел. |
| `RegistryAgentBackend` | Адаптер `AgentBackend` поверх существующего `NodeRegistry`. |
| `StubAgentBackend` | In-memory заглушка: фиксированные UUID-подобные id, `token = "stub-token"`, `desired = measure`, после `leave` — `leave_allowed`. |
| `ChatBackend` | `submit`, `cancel`, `check_attach`, `attach`, `disconnect`, `snapshot`. |
| `DispatcherChatBackend` | Тонкий адаптер `ChatDispatcher`: доступность запроса для SSE pre-check делегируется `ChatDispatcher::attach_status()`; локальной карты жизненного цикла и собственного TTL нет. |
| `EngineContextEstimator` | Адаптер `EngineGateway::estimate_context`. |
| `StubChatBackend` | Заглушка: `model_not_started`, `UnknownRequest`, пустой snapshot. |
| `StateProvider` / `RegistryStateProvider` / `StubStateProvider` | Источник `StateSnapshot`; `RegistryStateProvider` берёт узлы/модель/замеры из `NodeRegistry` и адрес из callback; заглушка отдаёт переданный/минимальный снимок. |
| `ContextEstimator` / `StubContextEstimator` | Оценка контекста; заглушка возвращает `nullopt`/`ModelNotStarted`. |

```cpp
// HttpServer
explicit HttpServer(EventLoop& loop, int port, StaticOptions static_options = {}, std::string bind_host = {});
bool bind();
const std::string& address() const;
int port() const;

// http_application.hpp
EventLoop::Dispatcher make_event_dispatcher(HttpDependencies dependencies);
```

### Маршруты агента

Общие проверки: `Content-Type: application/json` (допускается параметр
`charset`), иначе `415 protocol_error`; `X-Protocol-Version: 1`, иначе
`409 node_incompatible`; для `join` также `body.protocol_version == 1`.
Тело ограничено 1 МиБ средствами `net::HttpServer` (`413`). Ошибки имеют вид
`{"error":{"code":"<code>"}}`.

| Method + Path | Событие | Успех | Ошибки |
|---|---|---|---|
| `POST /agent/v1/join` | `HttpAgentJoinRequest` | `200 {swarm_id, node_id, token, heartbeat_ms, loss_timeout_ms, desired}` | `400 protocol_error`, `409 node_incompatible`, `409 protocol_error` для завершённой сессии, `413`, `415`, `429` |
| `POST /agent/v1/heartbeat` | `HttpAgentHeartbeatRequest` | `200 {server_ts_mono_ns, node_state, desired, next_heartbeat_ms, loss_timeout_ms}` | `400`, `404` (неизвестный узел), `409`, `413`, `415`, `429` |
| `POST /agent/v1/leave` | `HttpAgentLeaveRequest` | `202 {"requested":true}` | `400`, `404`, `409`, `413`, `415` |
| `GET /agent/v1/*` | — | `405`, `Allow: POST` | — |

Rate limiting (`net::RateLimiter`, ключ — `request.remote.host`):

- `join`: burst 5, refill 500 мс; превышение — `429 protocol_error` +
  `Retry-After: 1`;
- `heartbeat`: burst 20, refill 100 мс.

### Маршруты клиентского API

| Method + Path | Успех | Ошибки/особенности |
|---|---|---|
| `GET /api/v1/state` | `200` JSON `StateSnapshot` | `405` на не-GET; поля `state`, `model_state`, `flags`, `address`, `deploy_phase`, `progress`, `eta_ms`, `nodes[{name,role,memory_gb,layers[],rtt_ms,work_share_pct,state}]`, `speeds{s1_single_pc,baseline_mode,predicted_tok_s,actual_tok_s,last_answer_tok_s}`, `queue{active,waiting}` |
| `POST /api/v1/chat` | `202 {request_id, events_url, attempt}` (`Accepted`/`Duplicate`) | `400 protocol_error` (разбор `parse_chat_request`), `409` (`page_busy`/`model_not_started`/`disbanded`), `413` (>1 МиБ), `415`, `429 queue_full` + `Retry-After: 1` |
| `POST /api/v1/chat/{request_id}/cancel` | `200 {request_id, status}`: `cancelled` / `stopping` / `already_terminal` | `400 protocol_error` (невалидный UUID), `404 protocol_error` (неизвестный запрос) |
| `POST /api/v1/context/estimate` | `200 {tokens, limit, pct, available}` | при неготовой модели `200 {tokens:0, limit:8192, pct:0, available:false}`; ошибка движка `503 {error:{code}}`; `400`, `415` |
| `GET /api/v1/chat/{request_id}/events` | `200` SSE (`Content-Type: text/event-stream; charset=utf-8`, `Cache-Control: no-cache, no-transform`, `X-Accel-Buffering: no`, `retry: 3000`, ping 10 с) | `400` невалидный UUID, `404` неизвестный запрос, `409` уже подключён/поток завершён; обрыв клиента → `on_stream_disconnected`; после `done`/`error` поток закрывается, буфера повтора нет |

Ответы `error` всегда содержат `{"error":{"code":"..."}}`; для `429 queue_full`
добавляется `Retry-After: 1`.

### Использование `NodeRegistry`

`RegistryAgentBackend` различает хост по `node_hw_id` и запуск агента по
необязательному полю `agent_instance_id` (UUIDv4) в теле `join`. Повтор запроса
действующей сессии сохраняет идентификатор узла, номер пульса и ожидающий
выход. Для нового процесса на том же хосте инициатор выдаёт новый `node_id`,
заново записывает ресурсы и отсчитывает пульсы с начала. Запросы `heartbeat`
и `leave` с прежним `node_id` получают HTTP 404. Запоздавший `join` завершённой
сессии получает HTTP 409.

Для старых агентов без `agent_instance_id` повторный `join` после `Lost` или
`Left` открывает новую сессию. До этого он сохраняет прежний `node_id`
и отменяет ожидающий выход.

- `join` → `NodeRegistry::join(agent_instance_id=node_hw_id, name=hostname,
  NodeRole::Neighbor, MemoryBudget{ram_bytes, mem_available_bytes},
  NodeCaps{cores, mem_bw_Bps}, rpc_host=listen.iface)`;
- `heartbeat` → `ObservedState` (seq, rpc_state, deployment_id, rpc_port,
  measurements; отсутствующие поля сохраняют предыдущие значения) и
  `NodeRegistry::observe(node_id, observed)`; `Stale`/`VersionMismatch` → `200`
  с текущим состоянием, `UnknownNode` → `404 protocol_error`;
  `node_state` из `NodeRegistry::find`;
- После `leave` следующий пульс возвращает `desired.action = "leave_allowed"`.
  Выход завершается по истечении срока последнего пульса.
- При роспуске `disband` имеет приоритет над `leave_allowed`.
  Подтверждением служит следующий свежий пульс с тем же `deployment_id` и
  состоянием RPC `stopped` или `absent`. Реестр одновременно фиксирует
  `disband_confirmed` и переводит соседа в `Left`.

Чего нет в `NodeRegistry` и что адаптер хранит локально: `token` (фиктивный),
`engine`, `listen.rpc_port`, `caps.flags`, полный
`desired.action/mem_limit_bytes/rpc_mem_mib/threads/deadline_ms`,
`memory.{used,limit,peak}`, `rpc.progress_pct`, `rpc.memory_current_bytes`,
`last_error`. `swarm_id`/`node_id` отдаются в UUID-формате через локальную
биекцию `внешний UUID ↔ внутренний id`; `swarm_id` фиксирован `kStubSwarmId`.

В `create_command.cpp` HTTP и консоль используют общий `RegistryStateProvider`.
Он получает адрес после `bind()`, число слоёв из профиля GGUF и данные
очереди из `DispatcherChatBackend`. Если число слоёв неизвестно, поле
`work_share_pct` равно `null`.

### Статика UI

- Переменная `SWARM_UI_DIR` задаёт корень статики явно. По умолчанию
  `default_ui_options()` проверяет каталог исполняемого файла, его родителя
  и текущий рабочий каталог. В каждом из них ищет `index.html` по порядку
  в `web/dist`, `ui/dist` и `ui`, пропуская исходный проект Vite.
  Последним проверяется путь сборки `SWARM_UI_DIST_DIR`.
  При отсутствии корня/`index.html` один раз выводится предупреждение в
  `std::clog`.
- Маршруты: `GET /`, `GET /index.html`, `GET /assets/{...}` (до 31 сегмента
  после `/assets` через шаблоны роутера). API-префиксы `/api/`, `/agent/`
  статикой не перехватываются; неизвестный путь — `404`.
- Безопасность: запрещены `..`, `.`, dotfiles, обратный слэш, NUL, выход за
  канонический корень (включая symlink); directory listing отсутствует.
- Заголовки: `Content-Type` по расширению, `X-Content-Type-Options: nosniff`,
  `Cache-Control`: `no-cache` для `index.html` и прочих файлов,
  `public, max-age=31536000, immutable` для `/assets/...`; размер файла ≤
  16 МиБ; ошибки — JSON `{"error":{"code":"protocol_error"}}`.
- Метод не GET для существующего статического пути → `405` (`Allow: GET`);
  отсутствие корня/файла → `404` при работающем API.

### Ошибки

| Ситуация | HTTP | Тело |
|---|---|---|
| `bind()` вернул `false` | — | `create_command.cpp` печатает «Порт {port} занят. Укажите другой параметром --port», `EXIT_FAILURE` |
| `Content-Type` не JSON (JSON-маршруты) | 415 | `protocol_error` |
| Неверный `X-Protocol-Version` / `body.protocol_version` | 409 | `node_incompatible` |
| Битый JSON, отсутствующие/неверные поля | 400 | `protocol_error` |
| Неизвестный `node_id`/`swarm_id` в heartbeat/leave | 404 | `protocol_error` |
| Превышен лимит запросов агента | 429 + `Retry-After: 1` | `protocol_error` |
| Отказы чата | 400/409/413/429 | `protocol_error`/`queue_full`/`page_busy`/`model_not_started`/`disbanded` |
| Неизвестный запрос отмены/SSE | 404 | `protocol_error` |
| SSE уже подключён/завершён | 409 | `protocol_error` |
| Неизвестный путь/файл | 404 | `protocol_error` |
| `GET` на POST-маршрут | 405 + `Allow: POST` | `protocol_error` |
| `POST` на статический/GET-маршрут | 405 + `Allow: GET` | `protocol_error` |
| Тайм-аут ожидания события (3 с) | 503 | `cancelled` |

`401 auth_failed` зарезервирован на будущее, но не выдаётся.

### Зависимости

| Зависимость | Описание |
|---|---|
| `swarm::net` | `HttpServer`, `Router`, `ResponseWriter`, `Request`, `Response`, `SseStream`, `SseOptions`, `Endpoint`, `ServerConfig`, `RateLimiter`, `detect_lan_address()` |
| `swarm::dispatcher` | `ChatDispatcher`, `ChatEventSink`, `SseChatSink`, `parse_chat_request`, `parse_uuid`/`format_uuid`, `EngineGateway`, `ContextEstimate` |
| `swarm::registry` | `RegistryAgentBackend` поверх `NodeRegistry`/`heartbeat_parser`; библиотека `swarm_registry` |
| `loop/event.hpp`, `loop/event_loop.hpp` | События HTTP, `EventLoop::post`/`ioc` |
| `nlohmann_json`, `tl::expected`, `Boost.Asio` | JSON, ошибки парсинга, корутины/таймеры |

### Инварианты

- HTTP-обработчики не трогают `NodeRegistry`/`ChatDispatcher` напрямую:
  только `loop.post(Event)` и ожидание `reply`.
- Все дедлайны/таймеры — на `steady_clock`.
- `port == 0` → эфемерный порт на `127.0.0.1` (тесты); для рабочих портов
  привязка к выбранному LAN-адресу (`detect_lan_address()`), при отсутствии
  интерфейса — `127.0.0.1`; `address()` возвращает фактический адрес привязки.
- `bind()` идемпотентен по смыслу: повторный bind на занятом порту → `false`,
  `address()` пуст.
- Обработчики не захватывают `this` HTTP-сервера; используются указатель на
  `EventLoop` и `shared_ptr` на состояние. Владелец обязан гарантировать, что
  `EventLoop` переживает `HttpServer` и активные сессии.
- SSE-события идут через `net::SseStream` и `SseChatSink`; `attach_epoch`
  монотонен на io-потоке; после обрыва вызывается `disconnect` backend'а.
- `token` — фиктивная константа `stub-token`, `Authorization` не проверяется.

### Тесты

`tests/unit/initiator/http/`:

- `http_server-test.cpp` — bind/эфимерный порт/`address`, 405/404,
  заголовки `HttpResponse`, счётчики событий, повторный bind;
- `agent-protocol-test.cpp` — разбор/валидация join/heartbeat/leave,
  транспортные ошибки, сериализация;
- `agent-routes-test.cpp` — запросы агента через loopback, идемпотентность,
  ошибки, stale seq, rate limit join/heartbeat, leave-валидация, 405 на GET;
- `registry-backend-test.cpp` — `RegistryAgentBackend` с реальным
  `NodeRegistry` и `RegistryStateProvider`;
- `chat-routes-test.cpp` — `/api/v1/state`, 202/дубликат, отказы чата,
  429 `Retry-After`, 413 >1 МиБ, cancel-статусы, контекст (ready/unavailable/
  error), тайм-аут зависшего backend `503 cancelled`, 405/415;
- `dispatcher-backend-test.cpp` — `DispatcherChatBackend` поверх
  `ChatDispatcher::attach_status()` (терминал, повторный `request_id` после
  TTL, queued-запрос дольше TTL, истечение терминальной записи по `on_tick`,
  stale disconnect), `EngineContextEstimator` и отложенный callback;
- `sse-routes-test.cpp` — precheck 400/404/409, заголовки/`retry`/события,
  закрытие после терминала, уведомление об обрыве, закрытие при ошибке attach,
  сквозной поток через реальный `ChatDispatcher` + fake engine, остановка
  сервера с активным потоком;
- `state-json-test.cpp` — сериализация `StateSnapshot`;
- `static-files-test.cpp` — разрешение путей/MIME/traversal `StaticFiles`,
  `default_ui_options` с `SWARM_UI_DIR`;
- `static-routes-test.cpp` — `GET /`, `/index.html`, `/assets/...`, MIME,
  кэш/`nosniff`, 404/405, traversal/symlink, отсутствие корня, API не
  перехватывается.

Python-клиент (unit-тесты с mock `urlopen`):

```bash
python -B -m unittest discover -s tests/integration -v
# Ran 7 tests ... OK
```

Контрактные сценарии `tests/integration/engine_emulator/CONTRACTS.md`
проверяются HTTP-тестами маршрутов агента, клиентского API и SSE (fake engine/backend, включая
сквозной поток `HTTP → ChatDispatcher → SseChatSink → SSE`): `202 → accepted →
started → token… → done`, `too_long`/`queue_full`/`model_not_started`, отмена
из очереди/активного, `reset attempt=2`/`insufficient_memory`/роспуск
формируются диспетчером и доставляются через `SseChatSink`; HTTP-слой не
меняет эти поля.

## Известные ограничения

- `create_command.cpp` собирает рабочий инициатор с реальными адаптерами:
  `RegistryAgentBackend` поверх `NodeRegistry`, `DispatcherChatBackend` поверх
  `ChatDispatcher`, `EngineContextEstimator` поверх `Engine` и
  `RegistryStateProvider`. `ChatDispatcher::on_tick` вызывается периодическим
  таймером на `io_context` (100 мс). Заглушки `Stub*` остаются для автономных
  тестов и `make_default_dependencies()`.
- Доступность запроса в `DispatcherChatBackend` полностью определяется
  `ChatDispatcher::attach_status()`, поэтому после истечения TTL терминальной
  записи её очистка требует вызова `ChatDispatcher::on_tick()`.
- Проверка совместимости `engine`/подсети и реальные лимиты памяти в
  `AgentBackend` не реализованы (заглушка адаптера).
- `StaticFiles` не поддерживает `HEAD`, Range-запросы и сжатие; кэш
  `immutable` применяется ко всем `/assets/...`, а не только к хэшированным
  именам; resolve/stat/open и чтение файла выполняются синхронно на io-потоке.
- `EventLoop::stop()` до ответа не гарантирует `503`: сервер закрывает
  соединения при разрушении; для штатного завершения нужен graceful shutdown
  до остановки loop.
- Структурированного журналирования HTTP-событий пока нет (кроме
  предупреждения о недоступном UI-корне в `std::clog`).
