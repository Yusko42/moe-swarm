# Модуль swarm::http

## Ответственность
HTTP-сервер: API агентов, чат, статика

HTTP-сервер инициатора. Принимает `POST /agent/v1/join` и `POST /agent/v1/heartbeat`,
пакует сырое тело в событие `Event` и публикует его через `EventLoop::post`.
Парсинг JSON, валидация и мутация состояния — в `Dispatcher` (`create_command.cpp`),
не в этом модуле. Все обработчики выполняются на io-потоке `EventLoop`.

## Контракт

### Заголовки
- `http_server.hpp` — `HttpServer` и его `Session`.
- `http_server.cpp` — реализация сессии, акцептора и `detect_lan_ip()`.

### Типы
| Тип | Описание |
|-----|----------|
| `HttpServer` | Владеет `acceptor` на strand `io_context` из `EventLoop`, а также `EventLoop&` и `NodeRegistry&`. `bind()` — единственная точка входа; `address()` возвращает `LAN-IP:port`. Не имеет `run()`/`stop()` — их роль играет `EventLoop`. |
| `HttpServer::Session` | Одна HTTP-сессия на `tcp::socket`. Асинхронно читает запрос, роутит по `method`+`target`, публикует событие через `EventLoop::post`. После ответа закрывает соединение (keep-alive не обязателен для MVP). |
| `HttpResponse` | `{int status; std::string content_type; std::string body;}` — ответ диспетчера сессии; определён в `loop/event.hpp`. |

### Функции
```cpp
// HttpServer
explicit HttpServer(EventLoop& loop, NodeRegistry& registry, int port);
bool bind();                    // false = порт занят или bind/listen провалился
std::string address() const;    // "192.168.x.y:1042"
int port() const;               // фактический порт (0 → назначает ОС, для тестов)
```

### Маршруты
| Method + Path | Событие в `EventLoop` | Ответ |
|---------------|------------------------|-------|
| `POST /agent/v1/join` | `HttpJoinRequest` | 200 + `node_id`, `swarm_id`, `heartbeat_interval_ms`, `node_timeout_ms`, `model_state` |
| `POST /agent/v1/heartbeat` | `HttpHeartbeatRequest` | 200 + `node_state`, `model_state`, `commands: []` |
| всё остальное | — (404 сразу, без диспетчера) | 404 `{"error":{"code":"not_found"}}` |

Тела ошибок и коды формирует `Dispatcher` в `create_command.cpp`
по тому же контракту, что был в `cpp-httplib`-версии.

### Ошибки
| Ситуация | HTTP | Тело |
|----------|------|------|
| `bind()` вернул false | — | `create_command.cpp` печатает «Порт {port} занят. Укажите другой параметром --port», `EXIT_FAILURE` |
| Битый JSON в `/join` или `/heartbeat` | 400 | `{"error":{"code":"bad_json"}}` |
| Пустые `agent_instance_id`/`name` в `/join` | 400 | `{"error":{"code":"missing_fields"}}` |
| Пустой `node_id` в `/heartbeat` | 400 | `{"error":{"code":"missing_node_id"}}` |
| Неизвестный `node_id` в `/heartbeat` | 404 | `{"error":{"code":"unknown_node"}}` |
| Неизвестный маршрут или метод | 404 | `{"error":{"code":"not_found"}}` |

### Зависимости
| Зависимость | Описание |
|-------------|----------|
| `loop/event_loop.hpp` | `EventLoop&` — куда публикуются события |
| `registry/node_registry.hpp` | `NodeRegistry&` — пока `[[maybe_unused]]`, задел под autopilot |
| `boost::asio` | `io_context`, `tcp::acceptor`, `strand` |
| `boost::beast` | HTTP (`async_read`, `async_write`, `flat_buffer`) |

### Инварианты
- **Сессия не трогает `NodeRegistry`.** Парсинг JSON, валидация и мутация — в `Dispatcher`, вызываемом `EventLoop::run` на io-потоке. Сессия только читает/пишет сокет и публикует событие.
- **`bind()` использует только `SO_REUSEADDR`, без `SO_REUSEPORT`.** Второй `swarm create` на занятом порту должен получить `EADDRINUSE` (ФТ-1 п.5.3). Быстрый рестарт после `Ctrl+C` (`TIME_WAIT`) при этом работает.
- **`acceptor_` живёт на strand.** `net::make_strand(loop_.ioc())` в конструкторе; `async_accept` без дополнительного `make_strand`. При одном `io_context`-потоке strand не нужен, но страховка на будущее масштабирование.
- **`address()` возвращает реальный LAN-IP, не `0.0.0.0`.** `detect_lan_ip()` пропускает loopback, VPN-`/32` и `docker|br-|veth|virbr|tun|tap|amn|tailscale`.
- **Сессия живёт через `shared_ptr<Session>`.** `async_read`/`async_write`/`async_accept` держат `shared_from_this()`, поэтому объект не умирает до завершения операции.
- **`registry_` помечен `[[maybe_unused]]`.** В текущей версии не используется; вернётся в задаче про autopilot.

### Тесты
- Ручной smoke — по чек-листу из PR-описания (см. `curl`-сценарии в description).
- Автотесты — в задаче #19309 (`src/net/`); в этом модуле пока нет.

### Что **не** делает этот модуль
- Не парсит JSON (это `Dispatcher`).
- Не маршрутизирует `/api/v1/chat`, `/api/v1/state`, SSE (это `dispatcher`/`console`/`ui`).
- Не держит keep-alive: после ответа сессия закрывает сокет.
- Не связан с `src/net/`. Когда #19309 сделает `swarm::net::Server`, `http_server.cpp` будет звать его, а свою `Session`/`acceptor` удалит. Контракт маршрутов и тело события при этом не поменяются.