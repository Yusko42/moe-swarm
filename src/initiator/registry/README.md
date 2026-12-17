# Модуль swarm::registry

## Ответственность

Узлы роя, лимиты памяти (`--memory`), замеры, пары «желаемое/наблюдаемое»
состояние, адаптивные тайм-ауты по фазам, разграничение версий развёртывания.
Хранит последние замеры недоступных узлов для `/status` (ФТ-2 п.4.2),
проверенные диапазоны слоёв (сверка после загрузки модели) и кэш базового
замера «Скорость одного ПК» (S1, режим RAM / RAM+SSD) на время жизни роя.

Единственный источник истины о составе роя. Все публичные методы
thread-safe (внутренний `std::mutex`); сам реестр не запускает процессов
и не выполняет сетевых операций — только хранит и агрегирует.

## Контракт

### Заголовки

- `registry/node_registry.hpp` — `NodeRegistry`, `NodeRecord`,
  `MemoryBudget`, `timeouts::*`, `kPlacementMismatchLayerThreshold`.
- `registry/states.hpp` — доменные типы: `NodeRole`, `OperationPhase`,
  `AvailabilityContext`, `BaseMeasurementMode`, `ObserveResult`,
  `LayerRange`, `Measurements`, `NodeCaps`, `DesiredState`,
  `ObservedState`, `BaseMeasurement`, `VerifiedLayers`, `kNoDeployment`.

Проводные перечисления (`NodeState`, `ModelState`, `RpcState`) импортируются
из `swarm::types` (§7.3) — реестр их не дублирует:

```cpp
using types::NodeState;
using types::ModelState;
using types::RpcState;
```

### Типы

| Тип | Источник | Описание |
|---|---|---|
| `NodeState` | `swarm::types` | `Joining / Measuring / Idle / Assigned / Leaving / Left / Lost / Rejected` — §7.3 node_state. Соответствие FT-2.3.1: `Idle → «Подключен»`, `Assigned → «В составе»`, `Leaving/Left → «Выход»`, `Lost → «Недоступен»` |
| `ModelState` | `swarm::types` | `NotStarted / Placing / Ready / Answering / RebuildPending` — §7.3 model_state. Один на рой |
| `RpcState` | `swarm::types` | `Absent / Starting / Loading / Running / Stopping / Stopped / Failed` — §7.3 rpc_state. Только `Running` считается «serving» для `NodeState::Assigned` |
| `NodeRole` | `initiator` | `Initiator / Neighbor` — FT-2.3, колонка «Роль» |
| `OperationPhase` | `initiator` | `Join / Heartbeat / RpcStart / ModelLoad` — фаза сетевой операции для `timeouts::for_operation_phase`. **Не** `deploy_phase` §5.1 (baseline / measure / plan / rpc_start / loading_weights / warmup / verify); `deploy_phase` принадлежит `swarm::autopilot` |
| `AvailabilityContext` | `initiator` | `Ready / Deploying` — контекст детекта потери соседа (§8): 3000 мс / 15000 мс |
| `BaseMeasurementMode` | `initiator` | `RamOnly / RamAndSsd` — режим базового замера «Скорость одного ПК» |
| `ObserveResult` | `initiator` | `Ok / VersionMismatch / UnknownNode` — результат `observe()` |
| `LayerRange` | `initiator` | `[first, end)`, `empty()` при `first >= end` |
| `Measurements` | `initiator` | `rtt_us` (0 = не измерено), `bandwidth_bps` (0 = не измерено), `cpu_score` — §7.4. Реестр хранит, не измеряет |
| `NodeCaps` | `initiator` | `cores`, `memory_bandwidth_bps` — §6.1 caps; для `planner` |
| `DesiredState` | `initiator` | `deployment_id`, `layers`, `action` — ожидаемое размещение и действие узла |
| `ObservedState` | `initiator` | `deployment_id` + `rpc_state` + `rpc_port` + `seq` + `measurements` + `last_seen` — что узел репортит в heartbeat (§6.1). **Не содержит `layers`**: раскладка приходит отдельным `mark_verified()` от autopilot |
| `VerifiedLayers` | `initiator` | `deployment_id` + `range` — результат сверки autopilot'ом. Недействителен для другого `deployment_id` |
| `BaseMeasurement` | `initiator` | `mode` + `prompt_tps` + `gen_tps` + `captured_at` |
| `MemoryBudget` | `initiator` | `limit_bytes` + `available_bytes` — лимит `--memory` и `MemAvailable` при подключении |
| `NodeRecord` | `initiator` | Запись узла: identity (`node_id`, `agent_instance_id`, `name`, `role`), сеть (`rpc_host`), память, `caps` (`NodeCaps` — §6.1), `state` (`types::NodeState`), `desired`, `observed` (содержит `rpc_port`), `verified_layers` |

Константы:

- `kNoDeployment = 0` — sentinel отсутствия развёртывания.
- `kPlacementMismatchLayerThreshold = 1` — порог расхождения слоёв между `desired` и `verified` для `placement_mismatch()`.

### Функции

```cpp
explicit NodeRegistry(Clock clock = {});

// Identity. join/register_initiator идемпотентны по agent_instance_id:
// повторный вызов возвращает existing запись, обновляет last_seen,
// не перетирает поля. Join принимает NodeCaps (§6.1).
NodeRecord join(agent_instance_id, name, memory_limit_bytes, rpc_host);
NodeRecord join(agent_instance_id, name, NodeRole, MemoryBudget, NodeCaps, rpc_host);
NodeRecord register_initiator(agent_instance_id, name, MemoryBudget, NodeCaps);

// Чтение.
std::optional<NodeRecord> find(node_id) const;
std::vector<NodeRecord> snapshot() const;   // сортировка лексикографическая по node_id

// Желаемое / наблюдаемое.
bool set_desired(node_id, DesiredState);
ObserveResult observe(node_id, ObservedState);

// Явные переходы.
bool mark_left(node_id);      // терминально: observe()/mark_lost() его не перетирают
bool mark_lost(node_id);      // не терминально: следующий observe() восстанавливает
// mark_verified отклоняет запись в трёх случаях:
//   - узел в состоянии Left (терминально, §5.1);
//   - уже записана сверка с бо́льшим deployment_id (поздняя сверка
//     старого deployment не перетирает новую, §5.1);
//   - deployment_id меньше текущего desired.deployment_id (сверка
//     старого deployment при уже начатом новом).
bool mark_verified(node_id, deployment_id, LayerRange);

// Производные.
bool placement_mismatch(node_id) const;
std::optional<double> work_share(node_id, total_layers) const;

// Model state.
void set_model_state(ModelState);
ModelState model_state() const;

// Base measurement (S1): «первый выигрывает».
bool set_base_measurement(BaseMeasurement);
std::optional<BaseMeasurement> base_measurement() const;

// Детект потери.
bool is_stale(node_id, steady_clock::time_point now, AvailabilityContext = Ready) const;
```

Тайм-ауты (`namespace timeouts`):

- `for_operation_phase(OperationPhase)` — `{ready, deploying}` для сетевых операций (Join, Heartbeat, RpcStart, ModelLoad). Возвращает **фиксированные** значения; RTT-адаптация — TODO, после MVP (§13.3).
- `for_availability(AvailabilityContext)` — 3000 мс `Ready` / 15000 мс `Deploying` (§8).

### Ошибки

Реестр не бросает исключений. Результат — через возвращаемое значение:

| Результат | Когда | Реакция |
|---|---|---|
| `bool false` | Неизвестный `node_id` в `set_desired` / `mark_*` | Отличить «нет узла» от «не применилось» |
| `bool false` | `Left`-узел в `mark_lost` / `mark_verified` | Терминальное состояние: операция не применяется; вызывающий (loop, autopilot) игнорирует |
| `bool false` | `mark_verified` для `Left`-узла, при `verified->deployment_id > new` или `desired.deployment_id > new` | Поздняя сверка старого deployment не перезаписывает актуальную; вызывающий (autopilot) пишет в лог |
| `ObserveResult::UnknownNode` | `observe()` для неизвестного `node_id` | Запись не создаётся |
| `ObserveResult::VersionMismatch` | `desired.deployment_id != kNoDeployment` и не совпадает с `observed.deployment_id` | Запись сохраняется; autopilot решает |
| `set_base_measurement() == false` | Базовый замер уже зафиксирован | Не перезаписывается |
| `ObserveResult::Stale` | `existing.observed.seq > 0` и `observed.seq <= existing.observed.seq` | Сообщение отброшено, запись не меняется; `last_seen` не обновляется; HTTP 200 клиенту |

### Зависимости

| Зависимость | Описание |
|---|---|
| `types/types.hpp` | `NodeState`, `ModelState`, `RpcState`, `Bytes`, `NodeId`, `DeploymentId`, `to_string`, `parse_*` (§7.3 — единственный источник проводных значений) |
| `heartbeat_parser.{hpp,cpp}` | разбор `POST /agent/v1/heartbeat` |

### Инварианты

- `node_id` уникален и монотонно возрастает (`n1`, `n2`, …). Для активного `agent_instance_id` повторная регистрация обновляет только `last_seen`. После перехода в `Left` новая регистрация получает новый `node_id`, чтобы поздние пульсы прошлой сессии не влияли на текущую.
- `snapshot()` сортирует записи по `node_id` (лексикографически — детерминированный порядок).
- `observed.last_seen` всегда пишется реестром (`join`/`observe`) по `clock_()`. Аргумент `ObservedState::last_seen` игнорируется — иначе дефолтное epoch делало бы любой узел stale.
- `NodeState::Left` терминально для `node_id`: `observe()` и `mark_lost()` не перетирают его. `mark_lost()` возвращает `false` для `Left`-узла — вызывающий (loop) должен это игнорировать (запоздавший таймер потери на покинувшем рой узле).
- `NodeState::Lost` не терминально: следующий `observe()` с `rpc_state == Running` и **валидным** `verified_layers` для текущего `deployment_id` возвращает `NodeState::Assigned`.
`mark_verified()` записывает `verified_layers` только при выполнении трёх условий: узел не `Left`, нет уже записанной сверки с большим `deployment_id`, и `deployment_id >= desired.deployment_id`. Оба deployment-guard'а закрывают сценарии поздней сверки: `7 → 8 → late 7` (первый guard) и `desired_8 → late verified_7` (второй guard). `set_desired(N+1)` **не стирает** `verified_N`: `/status` для `Lost`-узла показывает последнюю известную сверку (ФТ-2 п.4.2); `placement_mismatch` и `observe` сами проверяют `deployment_id` при чтении.
- `NodeState::Assigned` ⇔ `observed.rpc_state == Running` **и** `verified_layers.has_value()` **и** `verified_layers->deployment_id == observed.deployment_id` **и** `verified_layers->range.count() > 0`. Всё остальное — `NodeState::Idle`. `observed.layers` не существует: раскладка приходит только от autopilot через `mark_verified()` (§5.1 verify phase).
- `observe()` сохраняет запись даже при `VersionMismatch`; mismatch — сигнал вызывающему, не отказ.
- `observe()` возвращает `Stale` и не изменяет запись, если `existing.observed.seq > 0` и `observed.seq <= existing.observed.seq` (§6.1: seq монотонен, дубликаты отбрасываются). `last_seen` тоже не обновляется — узел, который присылает только replay, должен перейти в `Lost`. `seq == 0` означает «не задано» и принимается только пока сохранённый счётчик равен нулю (`existing.observed.seq == 0`) — это путь для первого наблюдения и legacy-вызовов из тестов. В посреди потока (`existing.observed.seq > 0`) `seq == 0` отклоняется как `Stale`: иначе счётчик сбрасывался бы в 0, и устаревшее сообщение `seq=10` после `seq=11` прошло бы проверку (`10 > 0`) — регресс `11 → 0 → 10` (см. `Observe_SeqZeroRejectedAfterPositiveSeq`).
- `placement_mismatch()` возвращает `false`, если `desired.layers` или `verified_layers` не заданы, **или** `verified_layers->deployment_id != desired.deployment_id` (§5.1: сверка от старого деплоймента недействительна для нового).
- `is_stale(node_id, now, ctx)` сравнивает `now - last_seen > for_availability(ctx)`. Строго больше (не ≥). RTT не участвует: §8 задаёт фиксированные значения по контексту. Неизвестный `node_id` — `false`.
- `set_base_measurement()` — «первый выигрывает».
- `swarm_id_` — константа `"s1"` (TODO: сделать уникальным).
- Все публичные методы берут `std::lock_guard` на `mu_`.
- `work_share()` = `verified_layers->range.count() / total_layers`. `nullopt` для неизвестного узла, `total_layers == 0` или без `verified_layers`. Не сверяет `deployment_id` — решение «показывать или нет» за display-уровнем (для `Lost`-узла показываем последнюю сверку, ФТ-2 п.4.2).

### Тесты

`tests/unit/initiator/registry/`:

- **`states-test.cpp`** — round-trip `to_string`/`parse_*` для `NodeRole`, `OperationPhase`, `BaseMeasurementMode`; `LayerRange::empty`/`count`/`operator==`; дефолты `DesiredState`/`ObservedState`/`BaseMeasurement`. `types::NodeState/ModelState/RpcState` покрыты в `types-test.cpp` — здесь не дублируются.
- **`node-registry-test.cpp`** — идемпотентность `join`/`register_initiator`, `find`/`snapshot`, `observe` для известного/неизвестного узла, обновление `rpc_state`/`deployment_id`/`rpc_port`, `kNoDeployment` для пустого deployment.
- **`observe-test.cpp`** — `Observe_UnknownNode_DoesNotStore`; `Observe_ReportsVersionMismatch` (запись сохраняется); `Observe_DerivesNodeState` (Idle ↔ Assigned по `verified_layers` для текущего `deployment_id`); `Observe_LeftIsTerminal`; `MarkLost_DoesNotOverrideLeft`; `MarkLost_TransitionsIdleToLostAndBack`; `set_desired`/`mark_left` возвращают `false` для неизвестного; `model_state` round-trip; `set_base_measurement` «первый выигрывает»; `Observe_Stale_DoesNotUpdateState` (replay и out-of-order не меняют запись), `Observe_Stale_DoesNotRefreshLastSeen` (узел, присылающий только replay, переходит в `Lost`), `Observe_SeqZeroSkipsReplayCheck` (первое наблюдение с `seq=0` при `last_seq=0` — legacy-путь; оба наблюдения остаются принятыми), `Observe_SeqZeroRejectedAfterPositiveSeq` (регресс `11 → 0 → 10`: `seq=0` после `seq=11` и `seq=10` после `seq=11` отклоняются как `Stale`, счётчик сохраняется; затем `seq=12` принимается).
- **`timeouts-test.cpp`** — `for_operation_phase` значения из §5.1/§6.1/§8; `for_availability` = 3000/15000 мс; `is_stale` на границах (строго больше); неизвестный узел — не stale; `observe`/повторный `join` обновляют `last_seen`; RTT не участвует.
- **`placement-test.cpp`** — `mark_verified` записывает deployment/range, отклоняет `Left`-узлы; `placement_mismatch` для совпадения / расхождения на 1 / >1 / отсутствия одной стороны / неизвестного узла; `OldVerificationDoesNotApplyToNewDeployment`; `IgnoresVerificationForOtherDeployment`; `work_share` по `verified_layers`; `MarkVerified_RejectsLateVerificationFromOlderDeployment` (7 → 8 → late 7), `MarkVerified_RejectsVerificationOlderThanDesired` (`desired_8 → mark_verified(7)`).
- **`heartbeat-parser-test.cpp`** — `parse_heartbeat` проверяет типы и диапазоны всех полей `rpc`/`measurements`/`seq` до преобразования; отсутствующие поля сохраняют значения `previous`; `deployment_id` принимается числом или десятичной строкой, `> kMaxDeploymentId` отклоняется; `port` вне `[0, 65535]` отклоняется; `state` — только валидное имя; на любой ошибке `create_command` возвращает 400 без вызова `registry.observe()`.

## Известные ограничения

- **`swarm_id_` — константа `"s1"`.** В одной LAN два роя будут неразличимы. До MVP не блокер, после — сделать UUID v4 при `swarm create`.
- **`snapshot()` — лексикографическая сортировка.** Для `n1, n10, n11, n2, …` порядок не числовой. При большом рое (10+ узлов) — исправить на числовую сортировку по `node_id` или хранить `numeric_id` рядом с `next_id_`.
- **`for_operation_phase` — фиксированные значения.** RTT-адаптация (§8, формула `clamp(base + k*RTT, base, cap)`) не реализована. Это не дефект — зафиксированный MVP, расширение в §13.3.
- **`mark_verified` не пишет в `observed`.** Он обновляет только `verified_layers`. `observe()` сам пересчитывает `NodeState` из пары `(observed.rpc_state, verified_layers)`. Это позволяет `observe()` вызываться и до `mark_verified`, и после — без потери данных.
- **`seq == 0` в середине потока — ошибка контракта, но обрабатывается как `Stale`.** Парсер heartbeat принимает `seq=0` (поле опционально) — валидация «seq обязателен и > 0» на уровне парсера не делается, потому что это потребовало бы обновить все тесты, чьи JSON-тела не содержат `seq`. Вместо этого `observe()` отклоняет `seq=0` при `last_seq > 0` (см. `Observe_SeqZeroRejectedAfterPositiveSeq`). Следствие: агент, отправивший `seq=0` посреди потока, получит 200 OK, а его сообщение будет молча отброшено. Для L2 trusted network (§1.9) это приемлемо; если понадобится явный 400 — включается валидация в `heartbeat_parser`.

## Ссылки

- ФТ-2 (#19305): команда `/status`, состав роя, состояния узла.
- Архитектура §5.1 (фазы развёртывания), §6.1 (heartbeat), §7.3 (проводные значения), §7.4 (замеры), §8 (тайм-ауты).
- Архитектура §6.1 (heartbeat, `seq` монотонен, дубликаты отбрасываются).
