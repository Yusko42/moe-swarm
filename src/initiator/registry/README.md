# Модуль swarm::registry

## Ответственность
Узлы, лимиты (`--memory`), замеры, пары «желаемое/наблюдаемое» состояние, адаптивные тайм-ауты по фазам, разграничение версий. Хранит последние замеры недоступных узлов для `/status`, проверенные диапазоны слоёв, кэш базового замера на время жизни роя.

# Модуль swarm::registry

## Ответственность

Узлы роя, лимиты памяти (`--memory`), замеры, пары
«желаемое/наблюдаемое» состояние, адаптивные тайм-ауты по фазам,
разграничение версий развёртывания. Хранит последние замеры недоступных
узлов для `/status` (ФТ-2 п.4.2), проверенные диапазоны слоёв (сверка
после загрузки модели) и кэш базового замера «Скорость одного ПК» (S1,
режим RAM / RAM+SSD) на время жизни роя.

Единственный источник истины о составе роя. Все публичные методы
thread-safe (внутренний `std::mutex`); сам реестр не запускает процессов
и не выполняет сетевых операций — только хранит и агрегирует.

## Контракт

### Заголовки

- `registry/node_registry.hpp` — `NodeRegistry`, `NodeRecord`,
  `MemoryBudget`, `timeouts::*`, `kPlacementMismatchLayerThreshold`.
- `registry/states.hpp` — доменные типы: `NodeRole`, `NodeState`,
  `ModelState`, `Phase`, `BaseMeasurementMode`, `ObserveResult`,
  `LayerRange`, `Measurements`, `DesiredState`, `ObservedState`,
  `BaseMeasurement`, `kNoDeployment`.
- `registry/rpc_state.hpp` — `RpcState` (состояние RPC-процесса на узле).

### Типы

| Тип | Описание |
|---|---|
| `NodeRole` | `Initiator` / `Neighbor`. FT-2.3, колонка «Роль» |
| `NodeState` | `Connected` / `InComposition` / `Exit` / `Unavailable`. FT-2.3.1 |
| `ModelState` | `NotStarted` / `Placing` / `Ready` / `Responding` / `WaitingRebuild`. FT-2.2, один на рой |
| `Phase` | `Join` / `Heartbeat` / `RpcStart` / `ModelLoad` — фаза для адаптивного тайм-аута `timeouts::for_phase` |
| `BaseMeasurementMode` | `RamOnly` / `RamAndSsd` — режим базового замера «Скорости одного ПК» |
| `RpcState` | `Stopped` / `Running` / `Failed` — состояние rpc-server на узле |
| `ObserveResult` | `Ok` / `VersionMismatch` / `UnknownNode` — результат `observe()` |
| `LayerRange` | Контигуозный диапазон слоёв `[first, end)`. Пуст, если `first >= end` |
| `Measurements` | `rtt_us` (мкс, 0 = не измерено), `bandwidth_bps` (байт/с, 0 = не измерено), `cpu_score` (безразмерная). Источник — §7.4, реестр не измеряет, только хранит |
| `NodeCaps` | `cores`, `memory_bandwidth_bps` — статические характеристики железа, §6.1 caps; используются `planner` для прогноза §11 |
| `DesiredState` | `deployment_id` + `layers` — что autopilot/planner хочет видеть на узле |
| `ObservedState` | `deployment_id` + `rpc_state` + `layers` + `measurements` + `last_seen` — что узел репортит |
| `BaseMeasurement` | `mode` + `prompt_tps` + `gen_tps` + `captured_at` |
| `MemoryBudget` | `limit_bytes` + `available_bytes` — лимит `--memory` и `MemAvailable` на момент подключения |
| `AvailabilityContext` | `Ready` / `Deploying` — контекст детекта потери соседа (§8). В готовности — 3 с, при развёртывании — 15 с |
| `NodeRecord` | Запись узла: identity (`node_id`/`agent_instance_id`/`name`/`role`), сеть (`rpc_host`/`rpc_port`), память, `state`, `desired`, `observed`, `verified_layers` |
| `VerifiedLayers` | `deployment_id` + `range` — результат сверки autopilot'ом для конкретного развёртывания. Проверка от старого `deployment_id` недействительна для нового |
| `NodeRegistry` | Контейнер записей, единственный источник истины |
| `timeouts::PhaseConfig` | `base` + `rtt_multiplier` + `cap` для одной фазы |

Константы:

- `kNoDeployment = 0` — sentinel отсутствия развёртывания.
- `kPlacementMismatchLayerThreshold = 1` — порог расхождения числа слоёв
  между `desired` и `verified` для `placement_mismatch()`.

### Функции

```cpp
// Создание. Clock — подменяемые монотонные часы (дефолт: steady_clock::now).
explicit NodeRegistry(Clock clock = {});

// Identity. join() идемпотентен по agent_instance_id: повторный вызов
// возвращает существующую запись, не перетирая поля, и обновляет last_seen.
// join и register_initiator принимают NodeCaps — характеристики железа,
// репортируемые при регистрации (§6.1 caps).
NodeRecord join(const std::string& agent_instance_id, const std::string& name, 
                std::uint64_t memory_limit_bytes, const std::string& rpc_host);
NodeRecord join(const std::string& agent_instance_id, const std::string& name, NodeRole role, 
                MemoryBudget memory, NodeCaps caps, const std::string& rpc_host);
NodeRecord register_initiator(const std::string& agent_instance_id, const std::string& name, 
                              MemoryBudget memory, NodeCaps caps);

// work share для /status (FT-2.3): verified_layers->count() / total_layers. 
// nullopt для неизвестного узла, при total_layers == 0
// или без verified_layers. Не сверяет deployment_id — решение «показывать
// или нет» на стороне отображения (например, для недоступного узла
// показываем последнюю сверку, ФТ-2 п.4.2).
std::optional<double> work_share(node_id, std::uint32_t total_layers) const;

// Чтение.
std::optional<NodeRecord> find(const std::string& node_id) const;
std::vector<NodeRecord> snapshot() const;  // отсортировано по node_id

// Желаемое / наблюдаемое.
bool set_desired(const std::string& node_id, DesiredState desired);
ObserveResult observe(const std::string& node_id, ObservedState observed);

// Явные переходы состояния.
bool mark_exit(const std::string& node_id);         // терминально для node_id
bool mark_unavailable(const std::string& node_id);  // восстанавливается observe()
// Записывает результат сверки раскладки для конкретного deployment_id.
// Не трогает observed. Возвращает false для неизвестного node_id или
// для узла в состоянии Exit (вышедший узел не сверяется с новым деплоем).
bool mark_verified(const std::string& node_id, std::uint64_t deployment_id, LayerRange verified);

// Производные запросы.
bool placement_mismatch(const std::string& node_id) const;

// Model state (один на рой).
void set_model_state(ModelState state);
ModelState model_state() const;

// Кэш базового замера (S1). Первый вызов выигрывает, второй возвращает false.
bool set_base_measurement(BaseMeasurement measurement);
std::optional<BaseMeasurement> base_measurement() const;

// Тайм-ауты сети и детект потери.
// timeouts::for_phase(Phase) — PhaseTimeout{ready, deploying} для
//   сетевых операций с узлом (Join, Heartbeat, RpcStart, ModelLoad).
bool is_stale(const std::string& node_id,
              std::chrono::steady_clock::time_point now,
              AvailabilityContext ctx = AvailabilityContext::Ready) const;
// timeouts::for_availability(ctx) — порог потери соседа: 3000 мс в
//   готовности, 15000 мс при развёртывании.
std::chrono::milliseconds for_availability(AvailabilityContext ctx)

// Compat-shim для текущего httplib http_server.cpp (заменяется на observe()
// в ветке миграции на swarm::net).
bool update_rpc_state(const std::string& node_id, RpcState state,
                      const std::string& deployment_id, int port);
```

Формула тайм-аута: `effective_timeout(phase, node)` =
`clamp(base[phase] + k[phase] * RTT, base[phase], cap[phase])`.
Значения `base/k/cap` — в `timeouts::for_phase()`, без магических чисел
в вызывающем коде.

### Ошибки

Реестр не бросает исключений. Результат сообщается через:

| Результат | Когда возникает | Реакция |
|---|---|---|
| `bool false` | Неизвестный `node_id` в `set_desired` / `mark_*` / `update_rpc_state` | Вызывающий отличает «нет такого узла» от «изменение не применено» |
| `ObserveResult::UnknownNode` | `observe()` для неизвестного `node_id` | Запись не создаётся |
| `ObserveResult::VersionMismatch` | `desired.deployment_id` задан и не совпадает с `observed.deployment_id` | Запись всё равно сохраняется; autopilot принимает решение |
| `set_base_measurement() == false` | Базовый замер уже зафиксирован | Кэш не перезаписывается |

Исключения из `std::from_chars` внутри `update_rpc_state` не выходят —
малформед `deployment_id` трактуется как `false` без изменения записи.

### Зависимости

| Зависимость | Описание |
|---|---|
| `registry/states.hpp` | доменные типы |
| `registry/rpc_state.hpp` | `RpcState` |

### Инварианты

- `node_id` уникален и монотонно возрастает (`n1`, `n2`, …); `agent_instance_id` уникален, повторный `join`/`register_initiator` с тем же `agent_instance_id` возвращает существующую запись.
- `snapshot()` возвращает записи, отсортированные по `node_id` (детерминированный порядок для тестов и `/status`).
- `observed.last_seen` всегда пишется реестром (`join`/`observe`/`update_rpc_state`) по `clock_()`, а не берётся из аргумента `ObservedState`. Иначе дефолтное epoch делало бы любой узел сразу stale.
- `NodeState::Exit` терминально для node_id: ни observe(), ни mark_unavailable() его не перетирают. Возврат mark_unavailable() = false для вышедшего узла означает «операция не применена» (запоздавший таймер потери на узле, который уже покинул рой); loop должен это игнорировать. `NodeState::Unavailable` не терминально: следующий `observe()` с `rpc_state == Running` и непустыми `layers` возвращает `InComposition`.
- `NodeState::InComposition` ⇔ `observed.rpc_state == Running && observed.layers` непустой.
- `observe()` сохраняет запись даже при `VersionMismatch`; mismatch — сигнал вызывающему, а не отказ.
- `placement_mismatch()` возвращает `false`, если хотя бы одна из сторон (`desired.layers`, `verified_layers`) не задана, **либо** `verified_layers->deployment_id != desired.deployment_id` (§5.1: проверка одного развёртывания недействительна для другого; после `set_desired` с новым `deployment_id` до `mark_verified` нового результата `placement_mismatch` не сигналит).
- `is_stale(node_id, now, ctx)` сравнивает `now - observed.last_seen` с `timeouts::for_availability(ctx)` (3000 мс `Ready`, 15000 мс `Deploying`). RTT не участвует: §8 архитектуры задаёт фиксированные значения по контексту. Для неизвестного `node_id` — `false`.
- `effective_timeout(phase, node)` для неизвестного `node_id` — `base` фазы.
- `set_base_measurement()` — «первый выигрывает»; второй вызов не перезаписывает зафиксированный режим.
- `swarm_id_` в текущей версии — константа `"s1"` (TODO: сделать уникальным на LAN).
- Все публичные методы берут `std::lock_guard` на `mu_`; безопасно вызывать из любого потока.
- `work_share()` = `verified_layers->range.count() / total_layers`. Не хранится в `Measurements` (§7.4); `cpu.stat` — забота display/autopilot, не реестра.

### Тесты

- `tests/unit/initiator/registry/states-test.cpp` — round-trip `to_string`/`parse_*` для всех enum'ов; `LayerRange::empty`/`count`/`operator==`; дефолты `DesiredState`/`ObservedState`/`BaseMeasurement`.
- `tests/unit/initiator/registry/node-registry-test.cpp` — идемпотентность `join` по `agent_instance_id`, `register_initiator` (роль `Initiator`, `memory_available_bytes`), `find` для известного/неизвестного `node_id`, `snapshot` сортирует по `node_id`, `update_rpc_state` возвращает «meaningful» только на переходе в running / новом `deployment_id` / новом порту, отклоняет неизвестный `node_id` и малформед `deployment_id`.
- `tests/unit/initiator/registry/observe-test.cpp` — `observe()` для неизвестного `node_id` не создаёт запись; `VersionMismatch` сигналится, но запись сохраняется; вывод `NodeState` из `rpc_state`+`layers`; `Exit` терминален для `observe()` и `mark_unavailable()` (регресс `MarkUnavailable_DoesNotOverrideExit`: запоздавший таймер потери не воскрешает вышедший узел, последующий `observe()` с running+layers тоже); переход `Connected → Unavailable → InComposition` через `mark_unavailable` + `observe` (`MarkUnavailable_TransitionsConnectedToUnavailable`); `set_desired`/`mark_exit` возвращают `false` для неизвестного `node_id`; `model_state` default + round-trip; `set_base_measurement` — «первый выигрывает».
- `tests/unit/initiator/registry/timeouts-test.cpp` — `timeouts::for_phase` возвращает значения из §5.1/§6.1/§8; `timeouts::for_availability` = 3000/15000 мс; `is_stale` на границах обоих контекстов (строго больше, не ≥); `unknown node` — не `stale`; `observe`/повторный `join` обновляют `last_seen`; `is_stale` не читает RTT.
- `tests/unit/initiator/registry/placement-test.cpp` — `mark_verified` записывает `deployment_id` и `range`, отклоняет `Exit`-узлы; `placement_mismatch` для совпадения / расхождения на 1 (не mismatch) / расхождения > 1 (mismatch) / отсутствия `desired` или `verified` / неизвестного `node_id`; регресс `OldVerificationDoesNotApplyToNewDeployment` — после перестройки старая сверка не используется для нового `deployment_id`; `IgnoresVerificationForOtherDeployment` — сверка с чужим `deployment_id` не трактуется как совпадение и не перетирается.

## Ссылки

- ФТ-2 (#19305): команда `/status`, состав роя, состояния узла.