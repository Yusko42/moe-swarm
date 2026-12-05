# Модуль swarm::loop

## Ответственность
Однопоточный контекст ввода-вывода, единственный источник истины. Потоки HTTP, таймеры, сигналы процессов только публикуют события. Состояний гонки нет по построению. Все предельные сроки — на монотонных часах.

## Контракт

### Заголовки

- `src/initiator/loop/event.hpp` — тип `Event` и структуры событий (provisional, до появления общих типов).
- `src/initiator/loop/event_queue.hpp` — потокобезопасная очередь событий (MPSC: many producers, one consumer).
- `src/initiator/loop/event_loop.hpp` — сам цикл: единственный потребитель очереди, владелец `Dispatcher`.
- `src/initiator/loop/timer_service.hpp` — таймеры на `std::chrono::steady_clock`.

### Типы

#### События

| Тип | Описание |
|-----|----------|
| `Event` | `std::variant<HttpJoinRequest, HttpHeartbeatRequest, TimerExpired, ProcessExited, ConsoleCommand, ShutdownRequested>`. Все альтернативы копируемы и перемещаемы; `std::visit` даёт исчерпывающий switch на этапе компиляции. |
| `HttpJoinRequest` | `{std::string body; std::shared_ptr<std::promise<HttpResponse>> response;}` — сырое тело `POST /agent/v1/join`. |
| `HttpHeartbeatRequest` | То же для `POST /agent/v1/heartbeat`. |
| `HttpResponse` | `{int status = 200; std::string content_type{"application/json"}; std::string body;}` — заполняет dispatcher (loop-поток), читает HTTP-воркер после `future.get()`. |
| `TimerExpired` | `{std::uint64_t timer_id = 0;}` — таймер сработал, ровно один раз на `schedule()` (если не было `cancel()`). |
| `ProcessExited` | `{std::int64_t pid = 0; int exit_code = 0;}` — заполняется watcher'ом процессов (вне модуля). |
| `ConsoleCommand` | `{std::string line;}` — команда из консоли, парсинг и реакция — в dispatcher. |
| `ShutdownRequested` | Пустая структура для мягкой остановки. Сейчас не используется: `EventLoop::stop()` гасит очередь напрямую. Зарезервировано для будущего graceful drain. |

#### Механизмы

| Тип | Описание |
|-----|----------|
| `EventQueue` | MPSC-очередь. `push` из любого потока, `pop` только из одного. Внутри — `std::mutex` + `std::condition_variable` + `std::queue<Event>`. |
| `EventLoop` | Владеет `EventQueue` и `Dispatcher`. `post` из любого потока, `run` — ровно один раз из одного потока. |
| `TimerService` | Владеет рабочим потоком. `schedule`/`cancel` из любого потока, событие уходит через callback (обычно `EventLoop::post`). |

> **Provisional.** Когда появится общий модуль событий, содержимое `event.hpp` заменится на include без изменения контракта. Сейчас `Event` живёт в `loop/`, не в `types/`, потому что несёт HTTP-специфику (`std::shared_ptr<std::promise<HttpResponse>>`), которая не должна светиться в общем словаре.

### Функции

```cpp
// EventQueue
void push(Event event);                       // не блокирует; swallow после shutdown()
std::optional<Event> pop();                   // блокирует до события или shutdown(); возвращает nullopt после shutdown
void shutdown();                              // идемпотентно, будит pop()

// EventLoop
explicit EventLoop(Dispatcher dispatcher);    // Dispatcher = std::function<void(const Event&)>
void post(Event event);                       // = queue_.push(std::move(event))
void run();                                   // блокирует до stop(); вызывает dispatcher_ на каждом событии
void stop();                                  // = queue_.shutdown()

// TimerService
explicit TimerService(Callback callback);     // Callback = std::function<void(Event)>
std::uint64_t schedule(std::chrono::steady_clock::duration delay, Event event);  // возвращает timer_id
bool cancel(std::uint64_t timer_id);          // true — таймер существовал и не был отменён
void stop();                                  // join рабочего потока; вызывается из деструктора