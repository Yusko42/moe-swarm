# Модуль swarm::loop

## Ответственность
Однопоточный контекст ввода-вывода, единственный источник истины. Потоки HTTP, таймеры, сигналы процессов только публикуют события. Состояний гонки нет по построению. Все предельные сроки — на монотонных часах.

## Контракт

### Заголовки
- `event.hpp` — тип `Event`, `HttpResponse`, события.
- `event_loop.hpp` — `EventLoop`, обёртка над `io_context`.
- `timer_service.hpp` — `TimerService` на `boost::asio::steady_timer`.

### Типы
| Тип | Описание |
|-----|----------|
| `Event` | `std::variant<HttpAgentJoinRequest, HttpAgentHeartbeatRequest, HttpAgentLeaveRequest, HttpGetStateRequest, HttpChatSubmitRequest, HttpChatCancelRequest, HttpContextEstimateRequest, HttpChatEventsPrecheckRequest, HttpChatAttachRequest, HttpChatStreamDisconnected, TimerExpired, ProcessExited, ConsoleCommand, ShutdownRequested, LeaveTimeout, NodeLivenessCheck>`. Все альтернативы копируемы и перемещаемы; `std::visit` даёт исчерпывающий switch на этапе компиляции. |
| `HttpResponse` | `{int status; std::string content_type{"application/json"}; std::vector<std::pair<std::string, std::string>> headers; std::string body;}`. |
| HTTP-события | `HttpAgentJoinRequest`, `HttpAgentHeartbeatRequest`, `HttpAgentLeaveRequest`, `HttpGetStateRequest`, `HttpChatSubmitRequest`, `HttpChatCancelRequest`, `HttpContextEstimateRequest`, `HttpChatEventsPrecheckRequest`, `HttpChatAttachRequest`, `HttpChatStreamDisconnected`. Поле `reply` — continuation, диспетчер вызывает её на io-потоке; она не должна блокировать. `HttpChatStreamDisconnected` ответа не имеет. |
| `TimerExpired` | `{std::uint64_t timer_id;}`. |
| `ProcessExited` | `{std::int64_t pid; int exit_code; types::DeploymentId deployment_id; types::ErrorCode error_code;}`. Публикуется `Engine` при неожиданном завершении процесса (не при штатном `stop()`); `deployment_id`/`error_code` отсекают устаревшие события и передают классификацию `EngineOom`/`EngineCrashed`. |
| `ConsoleCommand` | `{std::string line;}`. |
| `ShutdownRequested` | EOF консоли завершает цикл после обработки последних команд и начатого роспуска. |
| `LeaveTimeout` | Проверка времени последнего пульса узла после разрешения выхода. |
| `NodeLivenessCheck` | Периодическая проверка доступности соседей; инициатор помечает устаревшие узлы как `Lost` и уведомляет Autopilot. |
| `EventLoop` | Обёртка над `boost::asio::io_context`. `post` thread-safe, `run` — ровно один поток, `stop` thread-safe, `ioc()` — для регистрации async-операций (HTTP-акцептор, таймеры). |
| `TimerService` | `asio::steady_timer` на `EventLoop::ioc()`. `schedule`/`cancel` — **только с io-потока** (обычно из диспетчера). |

### Функции
```cpp
// EventLoop
explicit EventLoop(Dispatcher dispatcher);   // Dispatcher = std::function<void(const Event&)>
void post(Event event);                      // thread-safe
void run();                                  // блокирует до stop(); ровно один поток
void stop();                                 // thread-safe
boost::asio::io_context& ioc();              // для async-операций

// TimerService
explicit TimerService(EventLoop& loop);
std::uint64_t schedule(std::chrono::steady_clock::duration delay, Event event);
bool cancel(std::uint64_t timer_id);         // true — таймер существовал и не был отменён
```

### Ошибки
Модуль не бросает собственных исключений. Исключение из `Dispatcher` пробрасывается
из `run()` наружу (это баг в диспетчере — не глотать, не вкусно).

### Зависимости
| Зависимость | Описание |
|-------------|----------|
| `boost::asio` | `io_context`, `executor_work_guard`, `steady_timer`, `post` |
| `std::variant` | размеченное объединение событий |
| `std::chrono::steady_clock` | все дедлайны (в `TimerService`) |
| `swarm::types` | — (сейчас не используется; `Event` — внутренний контракт `loop`, не часть общего словаря) |

### Инварианты
- **Один владелец состояния.** `NodeRegistry`, `Autopilot`, `Dispatcher` мутируются только в `Dispatcher`, только на io-потоке, вызвавшем `run()`.
- **`EventLoop::run` — ровно один поток.** Второй `run()` — ошибка проектирования; `io_context` рассчитан на один поток, но `post()` можно звать из любого.
- **`Event` не содержит указателей на изменяемое состояние.** Только значения, `std::shared_ptr` на sink в `HttpChatAttachRequest` и `std::function<void(HttpResponse)>`.
- **Все дедлайны — на `steady_clock`.** `system_clock` — только для записи «человеческого» времени в журнал.
- **`TimerExpired` срабатывает ровно один раз**, если не было `cancel`. После срабатывания или отмены запись удаляется.
- **`stop()` идемпотентен.** Сбрасывает `work_guard` и делает `ioc.stop()`.
- **`TimerService::schedule`/`cancel` — io-поток-only.** Не вызывать из других потоков; если нужно — завернуть в `loop.post`.
- **`HttpResponse` заполняется ровно один раз.** `reply` можно вызвать только один раз; вызывающий (`Session::send_response`) делает `async_write`.

### Что **не** делает этот модуль
- Не знает про HTTP-маршруты, JSON, `NodeRegistry` — это `Dispatcher` и `http/`.
- Не управляет процессами (`SIGCHLD` → `ProcessExited` — отдельный watcher).
- Не обрабатывает сигналы (`SIGINT`/`SIGTERM`) — это `main.cpp`, вызывает `loop.stop()`.
- За SSE и клиентский HTTP отвечает модуль `swarm::net` (`src/net/`).
