# Модуль swarm::initiator::engine

## Ответственность

Адаптер между диспетчером/автопилотом и внешним `llama-server`.
Реализует `dispatcher::EngineGateway` и управляет жизненным циклом
процесса `llama-server` через `swarm::process::ChildProcess`.

## Статус

**Реализовано полностью** (#19808). Компонент содержит:

- `LaunchConfig` + `build_args` — флаги запуска по §14.1 (v0.6, пин ≥b12658);
- `Engine` — жизненный цикл (`start` / `wait_ready` / `stop` / `probe` / `status`);
- `CompletionStream` — инкрементальный SSE-парсер `/completion`;
- `PlacementLogParser` — потоковый парсер диагностики раскладки из вывода `llama-server` (`-lv 5`);
- захват и постоянный асинхронный drain stdout/stderr процесса с привязкой к поколению запуска;
- `Engine::placement_observation()` — снимок фактической раскладки текущего запуска;
- `EngineGenerationHandle` + `GenerationState` — отмена через `cancellation_signal`;
- Gateway: `start_generation`, `estimate_context` (полноценные, не заглушки);
- Мониторинг процесса через `pidfd` (event-driven, `WNOWAIT` без reap);
- Классификация смерти (`ProcessKilled` vs `ProcessCrashed` vs `expected_stop`);
- Интеграционные тесты с эмулятором `engine_emulator/engine.py`.

## Контракт

### Заголовки

Публичные заголовки в `include/engine/`, реализации в `src/`.
Подключаются как `#include "engine/<header>.hpp"`.

| Заголовок | Назначение |
|---|---|
| `engine/launch_config.hpp` | `LaunchConfig`, `KvCacheType`, `LoadMode`, `build_args`. |
| `engine/engine.hpp` | `Engine`, `EngineStatus`, `ProbeResult`, `EnginePlacementObservation`. |
| `engine/placement_diagnostics.hpp` | `PlacementLogParser` — разбор строк `using device ...` и `load_tensors: layer ... assigned to device ...`. |
| `engine/engine_error.hpp` | `EngineError`, `to_string`, `to_error_code`. |
| `engine/completion_stream.hpp` | `CompletionStream`, `TokenText`, `DoneInfo`, `ErrorInfo`, `parse_error_response`. |
| `engine/generation_state.hpp` | `GenerationState` (shared между корутиной и handle). |
| `engine/generation_handle.hpp` | `EngineGenerationHandle` — конкретный `dispatcher::GenerationHandle`. |

### Типы

| Тип | Описание |
|---|---|
| `LaunchConfig` | Параметры запуска `llama-server`. Значения по умолчанию — Architecture MoE Swarm v0.6 §14.1. `n_gpu_layers` задаёт число выгружаемых повторяющихся блоков (без выходного слоя), `tensor_split` — доли повторяющихся блоков; `build_args()` преобразует их в фактические `-ngl` и `--tensor-split` с учётом выходного слоя `llama.cpp`. |
| `KvCacheType` | `F16` / `Q8_0` — тип KV-кэша (`--cache-type-k/v`). По умолчанию `Q8_0` (требует `-fa on`). |
| `LoadMode` | `None` / `Mlock` / `Mmap` — режим загрузки весов (`-lm`). На новых ревизиях заменяет `--no-mmap`/`--mlock`. |
| `EngineError` | Внутренние ошибки адаптера (не протокольные). |
| `EngineStatus` | Снимок состояния процесса: `rpc_state`, `port`, `deployment_id`, `last_error`. |
| `ProbeResult` | Результат `probe()`: `tok_s`, `output_tokens`, `timings`. |
| `TokenText` | Фрагмент текста из `/completion`. |
| `DoneInfo` | Терминальное событие с полями `reason`, `output_tokens`, `context_tokens`, `predicted_tok_s`, `timings`, `max_new_tokens_reached`. |
| `ErrorInfo` | Ошибка из SSE-chunk'а: `message`, `input_tokens?`, `limit?`. |
| `NoEvent` | Парсеру нужно больше байт. |
| `NextResult` | `variant<NoEvent, TokenText, DoneInfo, ErrorInfo, EngineError>`. |
| `GenerationState` | `atomic<bool> cancelled` + `cancellation_signal`. |

### Функции

```cpp
// Чистая функция. Возвращает argv для fork/exec:
// argv[0] = путь к llama-server, далее — флаги в фиксированном порядке (§14.1).
std::vector<std::string> build_args(const LaunchConfig& config,
                                    const std::filesystem::path& executable);

// Инкрементальный SSE-парсер.
tl::expected<void, EngineError> CompletionStream::feed(std::string_view bytes);
NextResult CompletionStream::next();
tl::expected<void, EngineError> CompletionStream::finish();
bool CompletionStream::done() const noexcept;

// Разбор тела ошибки llama-server (прямой объект или {"error":{...}}).
ErrorInfo parse_error_response(const nlohmann::json& json);

// Engine — lifecycle + gateway (см. разделы ниже).
```

### `Engine` — жизненный цикл

**Состояния (`types::RpcState`)**: `Absent` → `start()` → `Starting` →
`wait_ready()` 200 → `Running` → `stop()` → `Stopping` → `Stopped`.
`Failed` при неожиданной смерти процесса (не от `stop()`), с
`last_error = ProcessKilled | ProcessCrashed`.

**`start(config)`** — синхронный `fork/exec` через
`process::ChildProcess::spawn(Role::Engine, ...)` (ставит `oom_score_adj=500`,
`PR_SET_PDEATHSIG=SIGKILL`). Ставит `GGML_RPC_NO_RDMA=1` в окружение.
Запускает фоновый монитор `pidfd` через `asio::posix::stream_descriptor::async_wait`
(event-driven, без поллинга). Не ждёт `/health` — это задача `wait_ready()`.

**`wait_ready(timeout)`** — поллинг `GET /health` каждые 250 мс:
- 200 → `Running`, ok;
- 503 (loading) → continue;
- connection refused → если `state == Failed`, вернуть `last_error`;
- по таймауту → `ReadyTimeout` (state остаётся `Starting` — не падение).

**`stop()`** — асинхронный (не блокирует io-поток):
`monitor_cancel.emit()` → `expected_stop = true` ДО kill, чтобы монитор не
классифицировал; `state = Stopping` → SIGTERM → поллинг `waitid(WNOWAIT)` до 2 с →
SIGKILL (при таймауте) → поллинг до 1 с → `child->wait()` (reap, closes pidfd) →
`state = Stopped`, `last_error.reset()`.

**`probe()`** — одно-токенный streaming-запрос `/completion` с `n_predict=1`.
Возвращает `predicted_per_second` из `timings`. На реальной модели 1-токенная
генерация даёт `predicted_per_second = 0` (Э-2.1) — probe используется только
для liveness, фактическую скорость автопилот читает из `GenerationDone::predicted_tok_s`.

**`status()`** — снимок `EngineStatus` (read-only).

### Семантика `-ngl` / `--tensor-split` (закреплённая ревизия `llama.cpp`)

В `llama-model.cpp` (`load_tensors`) выходной слой имеет индекс `n_layer_all`
и учитывается в `-ngl`:

```cpp
i_gpu_start = max(n_layer_all + 1 - n_gpu_layers, 0);
act_gpu_layers = devices.empty() ? 0 : min(n_gpu_layers, n_layer_all + 1);
// device = upper_bound(normalized cumulative tensor_split,
//                      (il - i_gpu_start) / act_gpu_layers)
// output layer il == n_layer_all проходит ту же функцию
```

`LaunchConfig::n_gpu_layers` хранит число выгружаемых повторяющихся блоков.
`build_args()`:

- при `n_gpu_layers > 0` передаёт `-ngl = n_gpu_layers + 1` и увеличивает
  последний вес `--tensor-split` на 1 (выходной слой);
- при `n_gpu_layers == 0` передаёт `-ngl 0` и не меняет `--tensor-split`.

Благодаря этому фактические диапазоны повторяющихся блоков совпадают с
планируемыми, а выходной слой при любой выгрузке закрепляется на последнем
RPC-устройстве.

### Диагностика фактической раскладки (`[Э-03c]`, `-lv 5`):

- `LaunchConfig::placement_diagnostics = true` добавляет в argv `-lv 5`; `expected_layers` задаёт `n_layers_total`. Для `Baseline` диагностика выключена.
- После `spawn()` `Engine` забирает `ChildProcess::release_output_fd()` и постоянно читает объединённый stdout/stderr через `boost::asio::posix::stream_descriptor` на `io_context` цикла. Дренаж идёт всегда (даже без диагностики), чтобы заполненный pipe не блокировал `llama-server`; вывод не пишется в системный журнал.
- `PlacementLogParser` принимает произвольные чанки, ограничивает длину строки (8 КиБ, переполненные строки отбрасываются), игнорирует шум и извлекает:
  - `using device <name> (<description>)` — соответствие `RPC<n>` ↔ endpoint (для CPU такой строки нет; CPU сопоставляется с инициатором);
  - `load_tensors: layer <il> assigned to device <device>, is_swa = ...` — назначение повторяющихся слоёв `[0, expected_layers)` и отдельно выходного слоя `il == expected_layers`.
- Выходной слой не входит в `layer_to_device` и не должен попадать в диапазоны блоков; он сохраняется в `output_layer_device`.
- `Engine::placement_observation()` возвращает `EnginePlacementObservation` (`deployment_id`, `complete`, `parse_error`, карта слоёв, устройства и endpoints, `output_layer_device`). При выключенной диагностике, после `stop()`, смерти процесса или нового `start()` возвращается `std::nullopt`/новое поколение — данные старого запуска не смешиваются с новым.
- `Engine::placement_diagnostics_state()` различает `Pending` (активный запуск, слои ещё дренируются), `Ready` (все повторяющиеся слои разобраны) и `Failed` (`parse_error`, диагностика выключена или нет активного запуска). `placement_failure_reason()` возвращает причину `Failed`, чтобы `Autopilot::Verify` завершался быстро без ожидания тайм-аута.
- При EOF pipe вызывается `PlacementLogParser::finish()`, обрабатывая последнюю строку без завершающего `\n`.
- Формат строк относится к закреплённой ревизии `llama.cpp`; при неожиданном формате парсер/адаптер завершают проверку fail-closed (`PlacementMismatch`).

**Классификация смерти процесса** (монитор + `wait_ready`):
- `SIGKILL` при `expected_stop == false` → `ProcessKilled` (жертва
  cgroup-oomkill — единственный разумный сценарий после `oom_score_adj=500`);
- другой сигнал / non-zero exit → `ProcessCrashed`.

**`~Engine()`** — синхронный fallback `ChildProcess::stop()` (SIGTERM →
2 с → SIGKILL), если пользователь не сделал `co_await stop()`. Дополнительно
эмитит `monitor_cancel` для корректного завершения monitor-корутины.

**Не thread-safe**: все методы — только с io-потока `EventLoop::ioc()`.
`EventLoop&` должен пережить `Engine` и все активные корутины.

### `Engine` — gateway (dispatcher)

**`start_generation(request, callbacks)`** — возвращает `nullptr`, если
`state != Running`. Иначе запускает корутину:
1. `prepare_prompt` — `POST /apply-template` + `POST /tokenize` (отложенная
   проверка длины входа на живом сервере, §1.7).
2. Pre-check: `input_tokens >= kContextLimit` ⇒ `emit_error(ContextExceeded)`
   до `started` (dispatcher получит `TooLong`).
3. Движок вычисляет `remaining = kContextLimit - input_tokens` и
   `effective_max = min(requested, remaining)`. Без `max_new_tokens` он
   использует весь остаток. Парсер получает оба числа в `CompletionBudget`.
4. `emit on_started` с `deployment_id` из `config`.
5. `stream_generation` — `POST /completion` с `stream: true`, чтение SSE-чанков
   через `CompletionStream`, эмиссия `on_token` / `on_done` / `on_error`.
6. Короткое замыкание по `state.cancelled` между await'ами; слот
   `state.signal.slot()` привязан к `RequestOptions::cancel` каждой HTTP-операции.
7. При ошибке потока — `classify_stream_error` уточняет fallback по состоянию
   монитора и синхронному `peek_process_death` (`WNOWAIT`).

**`estimate_context(messages, callback)`** — вызывает `prepare_prompt` и
возвращает `ContextEstimate{tokens, limit: 8192, pct}`. При ошибке HTTP —
`EngineCrashed` / `ProtocolError`. При `state != Running` — `ModelNotStarted`.

### `CompletionStream`

Инкрементальный парсер SSE-потока от `POST /completion` (`stream: true`).
Обёртка над `net::SseParser`. Один экземпляр на HTTP-поток; не thread-safe.

**Семантика**:
- `feed` — принять байты из `ResponseStream::read_chunk()`. Возвращает ошибку при переполнении SSE-буфера или если поток уже в состоянии `malformed`.
- `next` — выдать следующее типизированное событие. Внутри перебирает SSE-события (пропускает `[DONE]` и неизвестные формы) до тех пор, пока не получит событие или SSE-буфер не опустеет (`NoEvent`).
- `finish` — вызывать после EOF. Возвращает `ok` iff было эмитировано `DoneInfo` или `ErrorInfo`. Иначе — `MalformedResponse` (поток оборвался без терминального события — например, `oom_exit` в эмуляторе; `Engine` классифицирует как `EngineOom` через мониторинг pidfd).
- `done` — `true` после эмита `DoneInfo`/`ErrorInfo`.

**Поля из SSE chunk'а**:
- При `stop_type=limit` парсер возвращает `ContextLimit`, если `truncated=true`, сумма токенов достигла 8192 или ответ занял весь остаток окна по предварительному подсчёту. Последняя проверка учитывает кэш промпта, когда `timings.prompt_n` отражает лишь часть входа.
- Если при `stop_type=limit` ответ достиг `effective_max` и в окне осталось место, парсер возвращает `Eos` с флагом `max_new_tokens_reached=true`. В остальных случаях завершения потока он возвращает `Eos` без флага. Значение `Stopped` выставляет `Engine` при отмене.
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

**Контракт `cancel()`**:
- **Идемпотентен**: первый вызов — atomic exchange на `cancelled` +
  `signal.emit(cancellation_type::all)`; повторные — no-op.
- **Не блокирует** (согласно `dispatcher::GenerationHandle`).
- **Только с io-потока** (`cancellation_signal::emit` не thread-safe).
- **`cancellation_signal` не ретроактивен**: если `cancel()` вызван до
  того, как engine назначил слот, слот не сработает. Engine **обязан**
  явно проверять `state.cancelled.load()` в безопасных точках корутины
  (после каждого `co_await`, до начала следующей HTTP-операции).

**Что engine делает после `cancel()`**:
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
| `swarm::types` | `ContextTokens`, `kContextLimit`, `DeploymentId`, `RpcState`, `DoneReason`, `ErrorCode` |
| `swarm::net` | `HttpClient`, `SseParser`, `Endpoint`, `RequestOptions`, `NetErrc` |
| `swarm::dispatcher` | `EngineGateway`, `GenerationHandle`, `GenerationRequest`, `GenerationCallbacks` |
| `swarm::process` | `ChildProcess`, `spawn(Role::Engine, ...)`, `ExitStatus` |
| `loop/event_loop.hpp` | `EventLoop&` — владелец io_context |
| `nlohmann_json` | Разбор HTTP-ответов и формирование `/completion`-тела |
| `tl-expected` | `tl::expected<T, EngineError>` |
| `Boost.Asio` | `awaitable`, `co_spawn`, `steady_timer`, `posix::stream_descriptor`, `cancellation_signal` |

### Инварианты

- `--split-mode layer` — всегда, никогда не `row` (§4.6).
- `--host` по умолчанию `127.0.0.1` (§6.3: движок только на loopback).
- `-ngl` / `--tensor-split` — преобразуются из числа повторяющихся блоков и их долей; при ненулевой выгрузке добавляется выходной слой (`-ngl + 1`, последний вес split + 1), чтобы фактические диапазоны совпадали с планом (см. раздел выше).
- `--threads` / `--threads-batch` — только если установлены явно
  (nullopt → llama-server применит свой дефолт).
- `--reasoning off` — по умолчанию (Qwen3 thinking off); отключается
  через `std::nullopt` в `LaunchConfig::reasoning`.
- `--no-context-shift` — обязателен (§1.7: иначе молчаливый сдвиг
  контекста вместо `done: context_limit`).
- `--no-slots` — обязателен (§6.3: стратегия отмены — закрытие
  соединения, а не мониторинг слотов).
- `GGML_RPC_NO_RDMA=1` выставляется в `setenv` перед каждым `start()`
  (§14.1, М-04f).
- `load_mode = None` по умолчанию (`-lm none`) — распределённый запуск
  без mmap (§1.6). `Mmap` — только для базового замера S1.
- `-fit off`, `--cache-ram 0`, `--poll 0`, `--no-op-offload`, `--no-repack`
  — явные дефолты закреплённой ревизии (М-04f чек-лист).
- `terminal_emitted` в `GenerationContext` гарантирует ровно один
  терминальный колбэк (`on_done` или `on_error`) на одну генерацию.
- `generation_epoch` защищает dispatcher от поздних колбэков после
  отмены/перезапуска.
- `peek_process_death` использует `WNOWAIT` — не забирает статус у
  monitor-корутины и `ChildProcess::wait()`.

### Тесты

**Unit** (`tests/unit/initiator/engine/`):
- `launch-config-test.cpp` — эталон §14.1 (распределённый случай 3 узла,
  30 GPU-слоёв, threads=8); CPU-only без RPC-флагов; `LoadMode` (`None`/`Mlock`/`Mmap`);
  `-lzm`, `-fit`, `--cache-ram`, `--poll`, `--no-op-offload`, `--no-repack`, `--props`;
  optional-флаги (`threads`, `threads_batch`, `metrics`, `reasoning`,
  `no_context_shift`, `flash_attention`); `kv_cache_type = F16`.
- `completion-stream-test.cpp` — нормальный поток, `stop_type=limit`,
  `[DONE]` no-op, EOF без stop → malformed, битый JSON, `error`-объект,
  byte-by-byte feed, несколько событий в одном feed, feed после done/malformed.
- `placement-diagnostics-test.cpp` — golden-строки CPU/RPC/выходного слоя,
  произвольные чанки, шум, конфликт слоёв, неполный набор, переполненная строка.
- `generation-handle-test.cpp` — идемпотентность `cancel()`, отсутствие
  подписчика, non-retroactive сигнал, все типы `cancellation_type`.
- `engine-lifecycle-test.cpp` — start/stop, double-start → `AlreadyRunning`,
  stop-before-start no-op, bad-exe → `SpawnFailed`, `wait_ready` timeout,
  in-test `/health` server, crash → `ProcessKilled`.
- `engine-gateway-test.cpp` — `start_generation` возвращает null при
  `state != Running`, happy path через `FakeLlamaServer`, `estimate_context`
  success / `ModelNotStarted`, `probe` success / `ConnectionFailed`.

**Integration** (`tests/integration/initiator/engine/`):
- `engine-emulator-test.cpp` — сквозные сценарии через
  `engine_emulator/engine.py`:
  - `NormalScenario` — **⚠ см. недочёт #1 ниже**;
  - `NeverReadyScenario` — `wait_ready` возвращает `ReadyTimeout`;
  - `CrashAfterKScenario` — `EngineCrashed` / `EngineOom`;
  - `OomExitScenario` — `EngineOom`;
  - `CancelScenario` — `done(Stopped)` после cancel;
  - `TooLongScenario` — pre-check `TooLong` до `started`;
  - `IgnoreCancelScenario` — сервер игнорирует разрыв, engine всё равно
    эмитит `done(Stopped)`;
  - `SlowLoadScenario` — 503 → 200 → генерация.

## Известные ограничения и недочёты

### Самое важное

1. **`NormalScenario` — false-positive.**
   В тесте эмулятор слушает на `port = pick_free_port()`, но
   `config.port = 18080` (фиксированное значение, не совпадает с `port`).
   Движок подключается не к тому порту → `wait_ready(10s)` падает →
   ранний `co_return` с `done=true` → `EXPECT_TRUE(done)` зелёный.
   Плюс нет ни одного `EXPECT` на `recorder` (tokens/started/done).
   **Фактически happy-path не проверяется.**
   *Починка:* `config.port = port;`, ждать терминала поллингом (как в
   остальных тестах), ассертить `recorder.done.size()==1`, `reason==Eos`,
   `output_tokens`, `context_tokens`, `predicted_tok_s`, непустые tokens.

2. **Рассогласование пина ревизии.**
   `launch_config` безусловно эмичит `-lm/-lzm/--poll/--no-op-offload/--no-repack`
   (эталон в тесте помечен «≥ b12658»), но `experiments/manifest.md` и
   `Dockerfile` всё ещё пинят **b12110/cd959ba**, рецепт сборки/субмодуль
   не обновлены. §14.1 прямо говорит: флаги добавляются «если присутствуют
   в закреплённой ревизии; всё сверяется [М-04f]». На b12110 части флагов
   может не быть → сервер откажет.
   *Починка:* поднять пин ≥b12658 + manifest + рецепт, прогнать М-04f;
   либо явно гейтить флаги.

### Функциональные / тайминговые баги

3. **`wait_ready(timeout)` не соблюдает свой deadline при зависшем `/health`.**
   Per-request `response_timeout = 180 s` (из `make_engine_client_config`),
   а проверка `deadline` происходит только *после* возврата запроса.
   Если сервер принял соединение и молчит, `wait_ready(60s)` реально ждёт ~180 s.
   Эмулятор `never_ready` отдаёт 503 мгновенно, поэтому тесты это не ловят.
   *Починка:* `opts.response_timeout = min(remaining, kHealthPollInterval…)`
   на каждый запрос.

4. **`prepare_prompt`: нет проверки `cancelled` между `/apply-template` и `/tokenize`.**
   README утверждает, что короткое замыкание закрыто явной проверкой —
   между этими двумя запросами её нет. Cancel в этом окне задерживается
   на один round-trip (потом ловится проверкой после `prepare_prompt`).
   Функционально не ломает, но README переоценивает гарантию.
   *Починка:* добавить `if (state->cancelled) …` либо поправить текст.

5. **`start_generation`: разыменование `*messages` без null-guard.**
   `request.payload` — `shared_ptr<const json>`; при nullptr это UB
   (и позже `messages->find("max_new_tokens")`). Диспетчер всегда кладёт
   непустой payload, но контракт gateway null-ptr не запрещает.
   *Починка:* дешёвая защита в начале (`if (!messages) { emit_error(...); return; }`).

6. **Мёртвая ветка в `stream_generation`.**
   Финальный `co_return tl::unexpected{EngineError::ConnectionFailed}`
   недостижим: до него доходит только EOF без терминала, а `parser.finish()`
   там всегда возвращает `MalformedResponse` (терминал уже был бы обработан
   и функция вышла бы раньше).
   *Починка:* убрать или заменить на явную классификацию.

### Гонки / ресурсы (низкая значимость)

7. **Владение pidfd у monitor-корутины.**
   `posix::stream_descriptor sd{ioc, child->pidfd()}` закрывает fd в
   деструкторе; `sd.release()` есть на всех нормальных выходах.
   Риск — только аномальное разрушение кадра корутины при teardown
   `io_context` без `co_await stop()`: деструктор `sd` закроет уже
   закрытый/переиспользованный номер fd.
   Предусловие «EventLoop переживает Engine и корутины» +
   `monitor_cancel.emit()` в `~Engine` это смягчают, но надёжнее
   RAII-release-guard или `dup(pidfd)`.

8. **`classify_stream_error` при штатном `stop()` с активной генерацией.**
   Если автопилот остановил движок, не остановив сначала диспетчер,
   `peek` увидит SIGTERM → `ProcessCrashed` → клиент получит
   `engine_crashed` вместо `stopped/disbanded`.
   Это вопрос порядка остановки (autopilot), не бага адаптера —
   зафиксированный инвариант.

### Контракт / семантика намеренно

9. **`params` молча игнорируется, `temperature` захардкожен 0.**
   §6.2 принимает `params`; движок читает только `max_new_tokens`.
   **Для MVP/temp-0 допустимо** (или пробрасывать
   sampling), иначе UI шлёт params в пустоту.

10. **Generic 400 (не context) → `EngineCrashed`, а не `ProtocolError`.**
    Ветка `has_error && !has_context` в `stream_generation`.
    Семантический выбор — подтвердить, что ожидается именно
    `engine_crashed` для «битого» запроса к серверу.

11. **`estimate_context` при успехе передаёт `ProtocolError` как code.**
    Интерфейс `EstimateCallback` требует code; при наличии value code
    игнорируется (соглашение). Передача `ProtocolError` семантически
    неверна, но безвредна.

12. **Движок ограничивает `max_new_tokens` остатком окна** (`min(v, remaining)`).
    Когда ответ занимает весь остаток, клиент получает `done` с причиной `context_limit` (§1.7).

### Дыры в тестах (сценарии из `CONTRACTS.md`, не автоматизированы)

13. **`hang` / idle-timeout** — нет теста, что адаптер распознаёт
    зависание и освобождает слот.
14. **Граница выхода 8191 → `done(context_limit)`**
    (`--input-tokens 8191 --chunks 4`) — нет.
15. **HTTP-400 `exceed_context_size_error` именно через тело ответа**
    (pre-check перехватывает ≥8192, ветка классификации 400 не
    упражняется) — нужен fake, отдающий 400 при малом tokenize.
16. **`estimate_context` во время генерации** и через эмулятор — нет
    (только fake-unit).
17. **Restart after stop** (`start→stop→start`) в lifecycle — нет.
18. **Gateway happy-path ждёт фиксированные 500 мс** — хрупко, заменить
    поллингом терминального события.

## Что **не** делает этот модуль

- Не владеет очередью запросов и SSE-событиями — это `dispatcher`.
- Не размещает слои и не считает бюджеты — это `planner`.
- Не общается с соседями по RPC — это штатный протокол `llama-server`.
- Не хранит тексты диалогов — это `dispatcher` (и только `payload` для
  идемпотентности/повтора).
- Не реализует `/api/v1/*` HTTP-роуты — это модули `http`, `console`, `ui`.