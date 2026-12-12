# Модуль swarm::initiator::http

## Ответственность

HTTP-сервер инициатора. Регистрирует маршруты агента (`POST /agent/v1/join`,
`POST /agent/v1/heartbeat`) поверх `swarm::net::HttpServer` и диспетчеризует
тело запроса через `EventLoop`, чтобы мутация состояния (`NodeRegistry`)
оставалась на io-потоке. Парсинг JSON, валидация и изменение состояния —
в `Dispatcher` (`create_command.cpp`), не в этом модуле.

Соответствует архитектуре v0.6 §9 и §7.1: сетевой стек — `swarm::net`
(Boost.Asio/Beast). Модуль — тонкая обёртка над ним; `cpp-httplib` больше
не используется.

## Контракт

### Заголовки

- `http_server.hpp` — `HttpServer` и вспомогательный `DispatchWaiter`.
- `http_server.cpp` — реализация, обработчики маршрутов и bridge
  «корутина ↔ dispatcher».

### Типы

| Тип | Описание |
|-----|----------|
| `HttpServer` | Владеет `swarm::net::HttpServer` и `EventLoop&`. Регистрирует обработчики маршрутов в конструкторе. `bind()` — единственная точка входа; `address()` возвращает `LAN-IP:port`, `port()` — фактический порт (эфемерный при `port == 0`). Не имеет `run()`/`stop()` — их роль играет `EventLoop`. |
| `DispatchWaiter` | Внутренний мост «корутина → dispatcher → корутина». Содержит `boost::asio::steady_timer` с максимальным expiry и `std::optional<HttpResponse>` — куда dispatcher кладёт ответ. Живёт в `std::shared_ptr`, чтобы пережить корутину, если она отвалилась раньше. |

### Функции

```cpp
// HttpServer
explicit HttpServer(EventLoop& loop, int port);
bool bind();                          // false: порт занят или bind/listen провалился (ФТ-1 п.5.3)
const std::string& address() const;   // "192.168.x.y:1042" (или "127.0.0.1:NNNN")
int port() const;                     // фактический порт

// Внутри http_server.cpp
template <typename RequestEvent>
boost::asio::awaitable<HttpResponse> dispatch_http_event(EventLoop& loop, std::string body);
```

### Маршруты

| Method + Path | Событие в `EventLoop` | Ответ |
|---------------|------------------------|-------|
| `POST /agent/v1/join` | `HttpJoinRequest` | 200 + `{swarm_id, node_id, heartbeat_interval_ms, node_timeout_ms, model_state}` |
| `POST /agent/v1/heartbeat` | `HttpHeartbeatRequest` | 200 + `{node_state, model_state, commands: []}` |
| `GET /agent/v1/*` | — (405 сразу, без диспетчера) | 405 + `Allow: POST` |
| всё остальное | — (404 сразу) | 404 + `{"error":{"code":"protocol_error"}}` |

### Ошибки

| Ситуация | HTTP | Тело |
|----------|------|------|
| `bind()` вернул `false` | — | `create_command.cpp` печатает «Порт {port} занят. Укажите другой параметром --port», `EXIT_FAILURE` |
| Битый JSON в `/join` или `/heartbeat` | 400 | `{"error":{"code":"bad_json"}}` |
| Пустые `agent_instance_id` / `name` в `/join` | 400 | `{"error":{"code":"missing_fields"}}` |
| Пустой `node_id` в `/heartbeat` | 400 | `{"error":{"code":"missing_node_id"}}` |
| Неизвестный `node_id` в `/heartbeat` | 404 | `{"error":{"code":"unknown_node"}}` |
| `GET` на зарегистрированный `POST` | 405 + `Allow: POST` | `{"error":{"code":"protocol_error"}}` |
| Неизвестный маршрут | 404 | `{"error":{"code":"protocol_error"}}` |
| `EventLoop::stop()` до диспетчера | 503 | `{"error":{"code":"cancelled"}}` |

Тела ответов и коды формирует `Dispatcher` в `create_command.cpp`.
Обёртка транслирует `HttpResponse.status` / `body` в `net::Response::json`.

### Зависимости

| Зависимость | Описание |
|-------------|----------|
| `swarm::net` | `HttpServer`, `Router`, `ResponseWriter`, `Request`, `Response`, `Endpoint`, `ServerConfig`, `detect_lan_address()` |
| `loop/event_loop.hpp` | `EventLoop&`, `EventLoop::post`, `EventLoop::ioc()` |
| `loop/event.hpp` | `HttpJoinRequest`, `HttpHeartbeatRequest`, `HttpResponse` |
| `boost::asio` | `steady_timer`, `use_awaitable`, `redirect_error` |

### Инварианты

- **HTTP-обработчик не трогает `NodeRegistry`.** Разбор JSON, валидация и
  мутация — в `Dispatcher`. Обработчик только постит событие через
  `EventLoop::post` и `co_await`-ит ответ.
- **Все дедлайны и таймеры — на `steady_clock`.** `DispatchWaiter::timer`
  использует `steady_timer` с `time_point::max()`.
- **`port == 0` → ОС выбирает эфемерный порт.** `local_endpoint()` после
  `bind()` даёт фактический порт, он возвращается из `port()`. Используется
  в тестах, чтобы параллельные тест-таргеты не конфликтовали.
- **`address()` возвращает реальный LAN-IP, не `0.0.0.0`.** Использует
  `swarm::net::detect_lan_address()` — пропускает loopback, VPN-`/32`,
  `docker|br-|veth|virbr|tun|tap|tailscale|vmnet|vethernet|hyper-v`.
  При отсутствии подходящего интерфейса — `127.0.0.1`.
- **`bind()` идемпотентен по смыслу**: первый вызов занимает порт, повторный
  на занятом → `false` через `swarm::net::HttpServer::bind()`, который
  бросает `std::system_error` с `NetErrc::address_in_use`.
- **Соединение с корутиной-обработчиком не переживает `~HttpServer`.**
  `swarm::net::HttpServer` закрывает сессии в деструкторе и force-closes
  их. Корутины получают `operation_aborted`, `DispatchWaiter` разрушается,
  `waiter->response` пуст; в этом случае корутина возвращает 503.

### Тесты

`tests/unit/initiator/http_server-test.cpp`:
- `BindsOnEphemeralPort` — `port() > 0`, `address()` оканчивается на `:port`.
- `PostJoinReachesDispatcher` — POST → 200, тело и `content_type` из
  диспетчера, `join_count == 1`.
- `PostHeartbeatReachesDispatcher` — то же для heartbeat.
- `RepeatedPostsAreDispatchedEachTime` — 5 последовательных POST →
  `join_count == 5`.
- `GetOnJoinReturns405` — GET на POST-маршрут → 405, диспетчер не затронут.
- `UnknownPathReturns404` — POST на неизвестный маршрут → 404,
  `protocol_error` в теле.
- `SecondBindOnSamePortFails` — второй `HttpServer` на занятом порту →
  `bind() == false`, `address()` пуст.

## Что **не** делает этот модуль

- Не парсит JSON (это `Dispatcher` в `create_command.cpp`).
- Не маршрутизирует `/api/v1/chat`, `/api/v1/state`, SSE — это модули
  `dispatcher`, `console`, `ui`.
- Не зовёт `swarm::net::HttpServer::stop()` — graceful drain будет в
  задаче про shutdown `create_command`.
- Не хранит `NodeRegistry` — сессия и так его не трогает; dispatcher
  получает реестр через захват в `make_dispatcher(registry)`.

## Известные ограничения

- `bind()` ловит `std::system_error` и возвращает `false` без разбора
  причины. `create_command.cpp` печатает «Порт занят» на **любую**
  ошибку bind (включая `permission_denied` на портах <1024,
  `invalid_argument` на битом адресе). Соответствует ФТ-1 п.5.3 для
  основного случая (занятый порт); различение ошибок — будущая задача.
- `HttpServer::address()` использует `detect_lan_address()`, который
  возвращает первый подходящий интерфейс. На машине с несколькими LAN
  это может быть не тот интерфейс, что нужен. В будущем — конфигурация
  через `--iface` или явный выбор из списка.