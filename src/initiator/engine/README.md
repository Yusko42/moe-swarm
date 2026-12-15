# Модуль swarm::initiator::engine

## Ответственность

Адаптер между диспетчером/автопилотом и внешним `llama-server`.
Реализует `dispatcher::EngineGateway` и управляет жизненным циклом
процесса `llama-server` через `swarm::process::ChildProcess`.

## Статус

**В разработке** (#19808). На первом коммите реализованы только
`LaunchConfig` и `build_args`; остальное — в последующих коммитах.

## Контракт

### Заголовки

- `engine/launch_config.hpp` — `LaunchConfig`, `KvCacheType`, `build_args`.

### Типы

| Тип | Описание |
|---|---|
| `LaunchConfig` | Параметры запуска `llama-server`. Значения по умолчанию — Architecture MoE Swarm v0.6 §14.1. |
| `KvCacheType` | `F16` / `Q8_0` — тип KV-кэша (`--cache-type-k/v`). По умолчанию `Q8_0` (требует `-fa on`). |

### Функции

```cpp
std::vector<std::string> build_args(const LaunchConfig& config,
                                    const std::filesystem::path& executable);
```

`build_args` — чистая функция. Возвращает argv для `fork/exec`:
`argv[0]` = путь к `llama-server`, далее — флаги в фиксированном порядке
(как в §14.1).

### `Engine` — жизненный цикл

Заголовок: `engine/engine.hpp`.

```cpp
struct EngineStatus {
    types::RpcState rpc_state = types::RpcState::Absent;
    std::uint16_t port = 0;
    types::DeploymentId deployment_id = 0;
    std::optional<EngineError> last_error;
};

class Engine final : public dispatcher::EngineGateway {
public:
    explicit Engine(EventLoop& loop,
                    std::filesystem::path executable = "llama-server");
    ~Engine() override;

    tl::expected<void, EngineError> start(const LaunchConfig&);
    boost::asio::awaitable<tl::expected<void, EngineError>>
        wait_ready(std::chrono::milliseconds timeout);
    boost::asio::awaitable<void> stop();
    EngineStatus status() const;
};
```

**Состояния (`types::RpcState`)**: `Absent` → `start()` → `Starting` →
`wait_ready()` 200 → `Running` → `stop()` → `Stopping` → `Stopped`.
`Failed` при неожиданной смерти процесса (не от `stop()`), с
`last_error = ProcessKilled | ProcessCrashed`.

**`start(config)`** — синхронный `fork/exec` через `process::ChildProcess::spawn(Role::Engine, ...)` (ставит `oom_score_adj=500`,⁠ `PR_SET_PDEATHSIG=SIGKILL`).⁠ Запускaeт фοнoвый монитoр `pidfd` через `asio::posix::stream_descriptor::async_wait` (event-driven, без поллинга). Не ждёт `/health` — это задача `wait_ready()`.︌

**`wait_ready(timeout)`** — поллинг `GET /health` каждые 250 мс:
- 200 → `Running`, ok;
- 503 (loading) → continue;
- connection refused → если `state == Failed`, вернуть `last_error`;
- по таймауту → `ReadyTimeout` (state остаётся `Starting` — не падение).

**`stop()`** — асинхронный (не блокирует io-поток):
`expected_stop = true` ДО kill, чтобы монитор не классифицировал;
`state = Stopping` → SIGTERM → поллинг `waitid(WNOWAIT)` до 2 с →
SIGKILL (при таймауте) → поллинг до 1 с → `child->wait()` (reap, closes
pidfd) → `state = Stopped`, `last_error.reset()`.

**Классификация смерти процесса** (монитор + `wait_ready`):
- `SIGKILL` при `expected_stop == false` → `ProcessKilled` (жертва
  cgroup-oomkill — единственный разумный сценарий после `oom_score_adj=500`);
- другой сигнал / non-zero exit → `ProcessCrashed`.

**~Engine()** — синхронный fallback `ChildProcess::stop()` (SIGTERM →
2 с → SIGKILL), если пользователь не сделал `co_await stop()`.

**Не thread-safe**: все методы — только с io-потока `EventLoop::ioc()`.
`EventLoop&` должен пережить `Engine` и все активные корутины.

### `CompletionStream`

Инкрементальный парсер SSE-потока от `POST /completion` (`stream: true`).
Обёртка над `net::SseParser`. Один экземпляр на HTTP-поток; не thread-safe.

Заголовок: `engine/completion_stream.hpp`.

```cpp
struct TokenText { std::string text; };
struct DoneInfo {
    types::DoneReason reason;
    std::uint32_t output_tokens;
    types::ContextTokens context_tokens;  // input + output
    double predicted_tok_s;
    std::optional<nlohmann::json> timings;
};
struct ErrorInfo {
    std::string message;
    std::optional<types::ContextTokens> input_tokens;
    std::optional<types::ContextTokens> limit;
};
struct NoEvent {};
using NextResult = std::variant<NoEvent, TokenText, DoneInfo, ErrorInfo, EngineError>;

tl::expected<void, EngineError> feed(std::string_view bytes);
NextResult next();
tl::expected<void, EngineError> finish();
bool done() const;
```

**Семантика**:

- `feed` — принять байты из `ResponseStream::read_chunk()`. Возвращает ошибку при переполнении SSE-буфера или если поток уже в состоянии `malformed`.
- `next` — выдать следующее типизированное событие. Внутри перебирает SSE-события (пропускает `[DONE]` и неизвестные формы) до тех пор, пока не получит событие или SSE-буфер не опустеет (`NoEvent`).
- `finish` — вызывать после EOF. Возвращает `ok` iff было эмитировано `DoneInfo` или `ErrorInfo`. Иначе — `MalformedResponse` (поток оборвался без терминального события — например, `oom_exit` в эмуляторе; `Engine` классифицирует как `EngineOom` через мониторинг pidfd).
- `done` — `true` после эмита `DoneInfo`/`ErrorInfo`.

**Поля из SSE chunk'а**:

- `DoneInfo::reason` — из `stop_type`: `"limit"` → `ContextLimit`, всё остальное (`"eos"`, `"stop"`, `"word"`) → `Eos`. `Stopped` из потока не приходит (выставляется `Engine` на cancel).
- `DoneInfo::output_tokens` — `tokens_predicted`; при отсутствии — `timings.predicted_n`.
- `DoneInfo::context_tokens` — `tokens_evaluated + tokens_predicted`; при отсутствии — `timings.prompt_n + timings.predicted_n`.
- `DoneInfo::predicted_tok_s` — `timings.predicted_per_second`.
- `DoneInfo::timings` — исходный объект `timings` из chunk'а (сохраняется для SSE-события `done`).
- `ErrorInfo::input_tokens` — `error.n_prompt_tokens`; `limit` — `error.n_ctx` (для `exceed_context_size_error`; на уровне `Engine` обычно ловится по HTTP 400 до старта потока).

**`[DONE]`** — стандартный терминатор OpenAI-compat; пропускается как no-op. `DoneInfo` всегда приходит отдельным chunk'ом с `stop: true` раньше.

### `EngineGenerationHandle` и `GenerationState`

`EngineGenerationHandle` — конкретная реализация
`dispatcher::GenerationHandle`, возвращаемая из `Engine::start_generation`.
Держит `shared_ptr<GenerationState>` вместе с корутиной engine; `cancel()`
сигналит корутине прервать работу.

Заголовки: `engine/generation_state.hpp`, `engine/generation_handle.hpp`.

```cpp
struct GenerationState {
    std::atomic<bool> cancelled{false};
    boost::asio::cancellation_signal signal;
};

class EngineGenerationHandle final : public dispatcher::GenerationHandle {
public:
    explicit EngineGenerationHandle(std::shared_ptr<GenerationState> state);
    void cancel() override;  // идемпотентен
    const std::shared_ptr<GenerationState>& state() const noexcept;
};
```

**Контракт `cancel()`**:

- **Идемпотентен**: первый вызов — atomic exchange на `cancelled` +
  `signal.emit(cancellation_type::all)`; повторные — no-op.
- **Не блокирует** (согласно `dispatcher::GenerationHandle`).
- **Только с io-потока** (`cancellation_signal::emit` не thread-safe).
- **`cancellation_signal` не ретроактивен**: если `cancel()` вызван до
  того, как engine назначил слот, слот не сработает. Engine **обязан**
  явно проверять `state.cancelled.load()` в безопасных точках корутины
  (после каждого `co_await`, до начала следующей HTTP-операции).

**Что engine делает после `cancel()`** (реализуется в
`Engine::start_generation`, коммит 7):

- Слот `state.signal.slot()` присоединяется к `net::RequestOptions::cancel`
  перед каждой HTTP-операцией. Одна `cancellation_slot` держит один
  обработчик — при последовательных запросах (`apply-template` →
  `tokenize` → `completion`) слот переприсваивается перед каждым.
- Короткое замыкание между `cancel()` и следующим запросом (cancel
  пришёл между await'ами, слот не подключён) закрывается явной
  проверкой `cancelled`.
- Engine эмитит `on_done(DoneReason::Stopped)` с **исходным**
  `generation_epoch`. Dispatcher в состоянии `Cancelling` увидит
  несовпадение epoch и освободит слот немедленно (`release_active();
  pump();`) — без ожидания `kCancelGrace` (см. `chat_dispatcher.cpp`).

### Ошибки

Внутренние ошибки адаптера — `EngineError` (в `engine/engine_error.hpp`).
Не протокольные; на провод уходят через `to_error_code()` как
`types::ErrorCode` в колбэках `EngineGateway` (`GenerationFailure::code`,
`EstimateCallback`).

| `EngineError` | `types::ErrorCode` | Ситуация |
|---|---|---|
| `AlreadyRunning` | `ProtocolError` | `start()` при активном процессе (§5.1: старый и новый экземпляры не сосуществуют) |
| `SpawnFailed` | `EngineCrashed` | fork/exec не удался |
| `PortBusy` | `EngineCrashed` | bind провалился |
| `ReadyTimeout` | `DeployTimeout` | `/health` не стал 200 за отведённый срок |
| `ConnectionFailed` | `EngineCrashed` | connect/read timeout, refusal, reset |
| `MalformedResponse` | `ProtocolError` | JSON/SSE не разобрался |
| `HttpClientError` | `ProtocolError` | 4xx от llama-server (кроме `exceed_context_size_error`) |
| `HttpServerError` | `EngineCrashed` | 5xx от llama-server |
| `ContextExceeded` | `TooLong` | 400 `exceed_context_size_error` (§1.7) |
| `ProcessKilled` | `EngineOom` | SIGKILL не от нашего `stop()` — жертва cgroup-oomkill (`oom_score_adj=500` ставит `spawn`) |
| `ProcessCrashed` | `EngineCrashed` | другой сигнал или non-zero exit |
| `Cancelled` | `Cancelled` | отменили через `GenerationHandle::cancel()` |

`to_string(EngineError)` — для логов, не для провода.

### Зависимости

| Зависимость | Описание |
|---|---|
| `swarm::types` | `ContextTokens`, `kContextLimit`, `DeploymentId` |

### Инварианты

- `--split-mode layer` — всегда, никогда не `row` (§4.6).
- `--host` по умолчанию `127.0.0.1` (§6.3: движок только на loopback).
- Если `n_gpu_layers == 0`, флаги `--rpc`, `--tensor-split`, `--main-gpu`
  не передаются.
- `--threads` / `--threads-batch` — только если установлены явно
  (nullopt → llama-server применит свой дефолт).
- `--reasoning off` — по умолчанию (Qwen3 thinking off); отключается
  через `std::nullopt` в `LaunchConfig::reasoning`.
- `--no-context-shift` — обязателен (§1.7: иначе молчаливый сдвиг
  контекста вместо `done: context_limit`).
- `--no-slots` — обязателен (§6.3: стратегия отмены — закрытие
  соединения, а не мониторинг слотов).

### Тесты

- `tests/unit/initiator/engine/launch-config-test.cpp` — эталон §14.1
  (распределённый случай 3 узла, 30 GPU-слоёв, threads=8); CPU-only
  без RPC-флагов; optional-флаги (`threads`, `threads_batch`, `mlock`,
  `metrics`, `reasoning`, `no_context_shift`, `flash_attention`);
  `kv_cache_type = F16`.