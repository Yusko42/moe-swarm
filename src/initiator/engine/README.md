# Модуль swarm::initiator::engine

## Ответственность

Адаптер между диспетчером/автопилотом и внешним `llama-server`.
Реализует `dispatcher::EngineGateway` и управляет жизненным циклом
процесса `llama-server` через `swarm::process::ChildProcess`.

## Статус

**В разработке** (#19808). На первом коммите реализованы только
`LaunchConfig` и `build_args`; остальное — в последующих коммитах.

## Контракт (в работе)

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