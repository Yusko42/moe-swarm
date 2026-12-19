# Модуль `swarm::initiator::autopilot`

## Ответственность

`Autopilot` — центральный координатор развёртывания модели на инициаторе. Он:

- поддерживает машину состояний роя (`idle → deploying → ready → disbanding`);
- последовательно выполняет семь фаз развёртывания (§5.1);
- назначает каждой попытке монотонный `deployment_id`;
- запускает перестройку при изменении состава роя;
- управляет подготовкой и освобождением удалённых RPC через desired/observed state в `NodeRegistry`;
- сверяет фактическую раскладку с планом после загрузки модели;
- при ошибке развёртывания останавливает backend, инициирует очистку удалённых RPC и возвращает рой в `idle`.

Состояние `failed` не используется для штатных ошибок развёртывания. Оно зарезервировано для фатальных ошибок самого инициатора.

## Статус

**Основная реализация Autopilot готова** (#19916): реализованы машина состояний, семь фаз, таймеры, интеграция с `planner`/`engine`/`dispatcher`, перестройка при изменении состава, роспуск и проверка раскладки через `PlacementProbe`. Очистка удалённых RPC публикует `rpc_stopped` для узлов с незавершённым `rpc_running`, выделенными слоями или активным RPC.

**Фактическая раскладка подключена:** `swarm create` (`src/initiator/create_command.cpp`) передаёт в `Autopilot` реальный `EnginePlacementProbe`, который берёт фактические диапазоны из диагностики `llama-server` (`-lv 5`, потоковый парсер `engine/placement_diagnostics.hpp`) и сопоставляет RPC-устройства с узлами `NodeRegistry` по endpoint. Фаза `Measure` по-прежнему использует уже доступные метрики `NodeRegistry` и не запускает удалённую команду `measure`.

Публичный контракт (`Autopilot`, `AutopilotConfig`, `DeployContext`, `Dependencies`) используется интеграционным кодом приложения. `PlacementProbe` возвращает `PlacementProbeResult` с `deployment_id`, чтобы устаревшие диагностические данные не могли подтвердить новую попытку.

## Проверка фактической раскладки

`Autopilot` не вычисляет фактическое размещение слоёв самостоятельно. Получение диагностических данных — ответственность адаптера Engine/интеграционного слоя, а сопоставление наблюдаемой раскладки с планом выполняет фаза `Verify`.

### Контракт `PlacementProbe`

`PlacementProbe` — callback из `Autopilot::Dependencies`. Он должен вернуть `std::optional<PlacementProbeResult>`, содержащий:

- `deployment_id` — идентификатор попытки, для которой собраны данные;
- `nodes` — фактически наблюдённые диапазоны слоёв для всех узлов запланированной раскладки.

Каждый элемент `nodes` содержит внутренний `node_id` реестра и `LayerRange`. Данные должны происходить из диагностики реально запущенного backend (например, из логов загрузки и сведений о RPC-буферах), а не восстанавливаться из планового `Placement`. Результат с другим `deployment_id` считается устаревшим.

Реализованный адаптер — `EnginePlacementProbe` (`autopilot/engine_placement_probe.hpp`):

- читает `Engine::placement_observation()` (потоковый разбор `-lv 5` строк `using device ...` и `load_tensors: layer ... assigned to device ...`);
- сопоставляет устройства RPC с соседями реестра по endpoint (`rpc_host:port`, порт по умолчанию 50052), а `CPU` — с инициатором;
- не использует плановые диапазоны, только проверяет полноту/непротиворечивость фактических назначений;
- возвращает `output_node_id` — внутренний id узла фактического размещения выходного слоя (`observation.output_layer_device` сопоставляется по тому же правилу);
- различает `Pending`/`Ready`/`Failed` (`probe_status()`/`failure_reason()`) для быстрого отказа `Verify`;
- fail-closed: нет данных, неполный набор, ошибка парсера, неизвестный/неоднозначный endpoint, отсутствие выходного слоя, неконтигуальные или пересекающиеся диапазоны → `std::nullopt`;
- узлы без слоёв не включаются; выходной слой (`layer == n_layers_total`) фиксируется отдельно и в диапазоны блоков не входит.

Возможные источники диагностических данных:

- логи загрузки модели (основной подтверждённый источник `[Э-03c]`);
- размеры RPC-буферов;
- доступные метрики памяти узлов.

Heartbeat агента сам по себе не является источником фактических диапазонов слоёв: протокол heartbeat не передаёт эту информацию.

Телеметрия памяти соседей поступает из heartbeat и связана с наблюдаемым `rpc.deployment_id`. Телеметрия инициатора снимается локально из cgroup процесса `swarm`; перед запуском Engine пик памяти сбрасывается, чтобы данные относились к текущей попытке развёртывания.

### Правила `Verify`

1. Результат проверки должен относиться к текущему `deployment_id`.
2. Проверяются все узлы, участвующие в запланированной раскладке; `mark_verified` записывается и для инициатора, если у него есть слои.
3. Проверяется структура результата: дубликаты/лишние/неизвестные узлы, пустые диапазоны, выход за `[0, n_layers_total)`, пересечения, разрывы и неполное покрытие всех слоёв.
4. Фактическое размещение сопоставляется с планом по диагностическим данным Engine и доступным метрикам памяти.
5. Диапазон каждого узла должен точно совпадать с планом.
6. Фактический узел выходного слоя (`PlacementProbeResult::output_node_id`) должен совпадать с плановым (`planned_output_node_id()`: последний RPC при выгрузке, инициатор для CPU-only).
7. Любое расхождение диапазона или выходного слоя означает `PlacementMismatch` (`placement_mismatch`).
8. Отсутствующий, неполный или устаревший результат не считается успешным совпадением. Если диагностика в состоянии `Pending` (логи ещё дочитываются), `Verify` ограниченно опрашивает `PlacementProbe` до дедлайна фазы; при отсутствии результата выставляется `PlacementMismatch`, при истечении таймера фазы — `ProbeTimeout`. При детерминированном `Failed` (`parse_error`, диагностика выключена, движок не запущен, ошибка маппинга) `Verify` завершается сразу с `PlacementMismatch` без ожидания тайм-аута.
9. При ошибке `Verify` развёртывание отменяется: локальный backend останавливается, удалённые RPC получают `rpc_stopped`, состояние роя возвращается в `idle`.
10. Только после успешной сверки выполняется пробная генерация на 256 токенов, сохраняется `actual_tok_s`, и уже после неё проверяется потребление RAM: локальный cgroup инициатора читается после генерации, а для соседей требуется heartbeat, полученный после `GenerationDone` (`observed.seq` строго больше зафиксированного в момент завершения генерации) с телеметрией текущего `deployment_id`; при отсутствии/устаревании — `CgroupUnavailable`, при превышении — `InsufficientMemory`, не `Ready`.

Выходной слой (`layer == n_layers_total`) не входит в диапазоны блоков и проверяется отдельным полем `output_node_id` по фактическому `output_layer_device` из диагностики `[Э-03c]`.

## Контракт

### Заголовки

Публичные заголовки находятся в `include/autopilot/`, реализации — в `src/`. Подключение выполняется через `#include "autopilot/<header>.hpp"`.

| Заголовок | Назначение |
|---|---|
| `autopilot/autopilot_config.hpp` | `AutopilotConfig`, `PhaseTimeouts` — статическая конфигурация и тайм-ауты фаз. |
| `autopilot/deploy_context.hpp` | `DeployContext` — снимок текущей попытки развёртывания. |
| `autopilot/autopilot.hpp` | `Autopilot`, `Dependencies`, `ConsoleCallback`, `PlacementProbe`, `PlacementProbeResult`, `ObservedLayers`. |
| `autopilot/engine_placement_probe.hpp` | `EnginePlacementProbe` — адаптер `Engine::placement_observation()` + `NodeRegistry` → `PlacementProbeResult`. |

### Интеграция с `console`

`Autopilot` не пишет в `std::cout` напрямую. Сообщения передаются через `Dependencies::on_console_message`. Владелец приложения связывает callback с `ConsoleWriter` или другим механизмом вывода в терминал.

| Команда console | Действие console / dispatcher | Вызов Autopilot |
|---|---|---|
| `/start` | Опубликовать событие команды и обработать его в `EventLoop` | `autopilot.on_start()` |
| `/disband` | Опубликовать событие команды и обработать его в `EventLoop` | `autopilot.on_disband()` |
| `/status` | Прочитать состояние Autopilot, Registry и Dispatcher | `state()`, `phase()`, `deployment_id()`, `actual_tok_s()`, `last_error_code()` и соответствующие snapshots компонентов |

`Autopilot` не зависит от реализации `console`: он получает только callback для исходящих сообщений и вызывается интеграционным кодом при обработке событий.

### Типы

| Тип | Описание |
|---|---|
| `PhaseTimeouts` | Предельные сроки фаз. Все значения — `std::chrono::milliseconds`; отсчёт ведётся по `steady_clock`. |
| `AutopilotConfig` | Путь к модели, путь к исполняемому файлу Engine, порт Engine и тайм-ауты. |
| `DeployContext` | `deployment_id`, текущая фаза, время начала и тайм-аут фазы, опциональный `Placement`, id таймера, флаг `baseline_done`, фактическая скорость `actual_tok_s`. |
| `Autopilot::Dependencies` | Указатели на `EventLoop`, `NodeRegistry`, `ChatDispatcher`, `Engine`, `TimerService`, а также callbacks вывода, проверки раскладки и завершения приложения. Владелец гарантирует время жизни компонентов. |
| `ObservedLayers` | Внутренний ID узла Registry и фактически наблюдённый `LayerRange`. |
| `PlacementProbeResult` | `deployment_id`, список `ObservedLayers` и `output_node_id` — внутренний id узла выходного слоя. |
| `types::SwarmState` | `Idle / Deploying / Ready / Disbanding / Failed` — состояние роя. |
| `types::DeployPhase` | `Baseline / Measure / Plan / RpcStart / LoadingWeights / Warmup / Verify` — текущая фаза. |
| `types::DeploymentId` | `uint64_t`, монотонный идентификатор попытки развёртывания. |

### Тайм-ауты по умолчанию

| Фаза | Значение по умолчанию | Примечание |
|---|---:|---|
| `Baseline` | 300 с | Однократный базовый замер S1. |
| `Measure` | 10 с | Сейчас используется для чтения уже доступных метрик Registry. |
| `Plan` | 100 мс | Построение раскладки. |
| `RpcStart` | 15 с | Ожидание подготовки назначенных RPC и освобождения исключённых RPC. |
| `LoadingWeights` | 300 с | Начальное значение; фактический дедлайн может уточняться по размеру модели и доступной полосе. |
| `Warmup` | 60 с | Прогрев модели. |
| `Verify` | 60 с | Проверка раскладки и пробная генерация. |

Значения настраиваются через `AutopilotConfig::timeouts`. Все дедлайны используют монотонные часы (`steady_clock`), а не системное wall-clock время.

### Функции

```cpp
Autopilot(AutopilotConfig config, Dependencies deps);

// Console commands.
void on_start();
void on_disband();

// Composition changes (internal registry IDs such as "n1", "n2").
void on_node_joined(std::string_view node_id);
void on_node_left(std::string_view node_id);
void on_node_lost(std::string_view node_id);

// Unexpected engine exit (ProcessExited event, fenced by deployment_id).
void on_engine_exited(types::DeploymentId deployment_id, types::ErrorCode code);

// TimerService callback.
void on_timer(std::uint64_t timer_id, types::DeploymentId deployment_id);

// Read-only observers.
types::SwarmState state() const noexcept;
types::DeployPhase phase() const noexcept;
types::DeploymentId deployment_id() const noexcept;
std::optional<double> actual_tok_s() const noexcept;
std::optional<types::ErrorCode> last_error_code() const noexcept;
```

`on_node_*` принимает внутренний строковый ID `NodeRegistry` (`n1`, `n2`, ...), а не внешний UUID. Преобразование UUID ↔ внутренний ID выполняется интеграционным слоем (`RegistryAgentBackend`).

### Правила автопилота

- **Один владелец состояния.** `Autopilot` мутируется только в io-потоке `EventLoop`. Все публичные методы вызываются строго из этого потока; внутренних мьютексов нет.
- **Семь фаз по порядку.** `Baseline → Measure → Plan → RpcStart → LoadingWeights → Warmup → Verify`. Переход к следующей фазе происходит после успешного завершения текущей либо по тайм-ауту `TimerService`.
- **Монотонный `deployment_id`.** Идентификатор увеличивается при каждой новой попытке, включая перестройки. События, callbacks и телеметрия старой попытки не должны подтверждать новую.
- **Старый и новый backend не сосуществуют.** Перед запуском нового экземпляра Engine предыдущий должен полностью остановиться. Узлы новой раскладки получают `action = rpc_running` с новым `deployment_id`, диапазоном слоёв и параметрами запуска RPC. Узлы, исключённые из новой раскладки, получают `action = rpc_stopped`, адресованный deployment, который они подготавливали или на котором работали.
- **Параметры запуска RPC.** Autopilot передаёт `mem_limit_bytes` из лимита памяти узла, `rpc_mem_mib` из результата Planner, `threads` из `caps.cores` и `deadline_ms` из динамической оценки загрузки модели. Если оценка недоступна, используется `timeouts.loading_weights`. Выбор `caps.cores` как значения `threads` — текущая политика верхней границы CPU, а не отдельное правило архитектурного wire-контракта.
- **Подтверждение остановки RPC.** Для доступного исключённого узла переход к `LoadingWeights` разрешён только после свежего heartbeat (seq больше сохранённого при публикации `rpc_stopped`) с тем же `deployment_id` и observed `rpc_state = stopped` или `absent`. Для временно недоступных узлов желаемое действие сохраняется и не блокирует перестройку.
- **S1 — one-shot.** Базовый замер «скорость одного ПК» выполняется один раз за время жизни роя. Результат кэшируется через `NodeRegistry::set_base_measurement`. Если потеря узла прерывает `Baseline`, кэшируется состояние «не измерено» (`gen_tps == 0`); последующие перестройки и `/start` не запускают S1 повторно.
- **Measure использует доступные данные.** Текущая реализация считает наличие метрик памяти, RTT и полосы в `NodeRegistry`, но не инициирует удалённую команду `measure` и не ждёт свежий бенчмарк.
- **Ошибки → `Idle`, не `Failed`.** Ошибка развёртывания (нехватка памяти, тайм-аут, `placement_mismatch`, ошибка Engine или потеря узла) останавливает backend, инициирует освобождение удалённых RPC и возвращает рой в `Idle`. `Failed` зарезервирован для фатальных ошибок инициатора.
- **Перестройка при изменении состава.** События `on_node_joined/left/lost` обрабатываются с учётом текущего состояния. В `Ready` изменение состава инициирует новое развёртывание с новым `deployment_id`; политика Dispatcher определяет, нужно ли дренировать или перезапустить активный ответ.
- **Сверка раскладки.** После `Warmup` требуется результат `PlacementProbe` для каждого узла плана и фактический узел выходного слоя. Отсутствие источника, неполный набор, устаревший `deployment_id`, структурные ошибки, несовпадение диапазонов или выходного слоя отменяет развёртывание (`PlacementMismatch`); детерминированная ошибка диагностики завершает `Verify` сразу. После сверки выполняется пробная генерация на 256 токенов; значение `GenerationDone::predicted_tok_s` сохраняется в `DeployContext::actual_tok_s` только после проверки памяти, включая свежий heartbeat соседей после генерации.
- **Очистка при ошибке.** При отмене Autopilot сначала прекращает активные генерации и дожидается остановки локального Engine. Затем публикует `rpc_stopped` для узлов с незавершённым `rpc_running`, выделенными слоями или активным RPC. Для работающего RPC используется наблюдаемый `deployment_id`; если RPC ещё не запущен — ID незавершённого `rpc_running`. Это предотвращает ситуацию, когда удалённый RPC остаётся запущенным после возврата роя в `Idle`.
- **Роспуск.** `on_disband()` переводит рой в `Disbanding`, отменяет активную генерацию и останавливает Engine. Затем доступным соседям публикуется `action = disband`. Подтверждение определяется по свежему observed heartbeat с остановленным RPC; ожидание ограничено 3000 мс, потерянные/устаревшие узлы не блокируют завершение. После этого вызывается `Dependencies::on_shutdown`; владелец приложения должен штатно остановить `EventLoop`.

### Ошибки

| Ситуация | Код (`types::ErrorCode`) | Реакция |
|---|---|---|
| `planner::plan` сообщает о нехватке памяти | `InsufficientMemory` | Сообщение о требуемой и доступной памяти, остановка backend, очистка RPC, рой → `Idle`. |
| Тайм-аут фазы | `DeployTimeout` (для `Verify` — `ProbeTimeout`) | Остановка backend, очистка RPC, рой → `Idle`. |
| Нет или невалиден результат `PlacementProbe` | `PlacementMismatch` | Отмена развёртывания и очистка RPC. |
| Пробная генерация не вернула токены | `ProbeTimeout` | Остановка backend, очистка RPC, рой → `Idle`. |
| Ошибка запуска/работы Engine | Код, преобразованный из `EngineError` | Остановка/очистка backend, рой → `Idle`. |
| Потеря узла во время развёртывания | Зависит от фазы и возможности продолжить | Узел исключается из текущего состава; развёртывание/перестройка выполняется заново либо завершается ошибкой. |
| Ошибка повторного восстановления активного ответа | `RecoveryFailed` | Остановка backend, отклонение/завершение восстановления, рой → `Idle`. |

### Зависимости

| Зависимость | Назначение |
|---|---|
| `swarm::types` | `SwarmState`, `DeployPhase`, `DeploymentId`, `ErrorCode`, `NodeId`. |
| `swarm::registry` | `NodeRegistry` — состав узлов, desired/observed state, метрики, модельное состояние и кэш S1. |
| `swarm::dispatcher` | `ChatDispatcher` — статус модели, управление активным ответом, перестройка и остановка генераций. |
| `swarm::engine` | `Engine` — запуск, ожидание готовности, остановка, прогрев, probe и генерация. |
| `swarm::planner` | `planner::plan` — построение раскладки по доступным характеристикам узлов. |
| `PlacementProbe` | Обязательный callback фактической раскладки для фазы `Verify`; `placement_probe_status`/`placement_probe_failure_reason` — опциональные callbacks статуса для быстрого отказа. |
| `EventLoop` | Единственный поток исполнения публичных методов и callbacks Autopilot. |
| `TimerService` | Таймеры фаз и ограниченного ожидания подтверждений роспуска. |

### Инварианты

- Все публичные методы вызываются строго на io-потоке `EventLoop`.
- Старый и новый экземпляры локального Engine не работают одновременно.
- `deployment_id` монотонно возрастает при каждой попытке.
- Все предельные сроки измеряются через `steady_clock`.
- Ошибка развёртывания приводит к `Idle`, а не к `Failed`.
- Любое расхождение фактического диапазона слоёв с планом означает `PlacementMismatch`.
- Публикация `rpc_stopped` не равна фактической остановке удалённого процесса: завершение подтверждается свежим observed state.

## Известные ограничения (MVP)

1. **Идентификаторы узлов.** `on_node_*` принимает `std::string_view` — внутренний ID реестра (`"n1"`, `"n2"`, ...), а не `types::NodeId`/UUID. Преобразование выполняется в `RegistryAgentBackend`; унификация типов ID остаётся отдельной задачей.
2. **Удалённые замеры.** Фаза `Measure` пока не запускает команду `measure`; она использует только уже имеющиеся значения Registry. Полноценная оркестрация замеров зависит от реализации `neighbor/agent`.
3. **Фактическая раскладка.** Подключена в `swarm create` через `EnginePlacementProbe` и диагностику `llama-server` (`-lv 5`). Формат логов относится к закреплённой ревизии `llama.cpp`; при его изменении проверка должна оставаться fail-closed (`PlacementMismatch`). Сопоставление устройств с узлами опирается на endpoint из `using device ...`; выходной слой проверяется отдельно (`output_node_id`). Семантика `-ngl`/`--tensor-split` синхронизирована с `llama-model.cpp`: `build_args()` добавляет выходной слой к `-ngl` и последнему весу `--tensor-split` при наличии выгрузки.
4. **Метрики `/status`.** Autopilot предоставляет `actual_tok_s()` после успешной пробной генерации (сейчас туда записывается `GenerationDone::predicted_tok_s) и `last_error_code()` после ошибки. Прогресс загрузки и ETA не вычисляются самим модулем и требуют отдельного источника данных/агрегации.
5. **Агент.** Исполнение `rpc_running`, `rpc_stopped`, `disband` и самостоятельная очистка при потере связи реализованы в `neighbor/agent`; совместимость внешнего контракта проверяется на уровне `Action` и observed heartbeat.

## Интеграция с `console`

`console/` отвечает за чтение `stdin`, разбор пользовательских команд и передачу событий в `EventLoop`. Autopilot не зависит от `console` напрямую: интеграционный слой вызывает его методы при обработке соответствующих событий. Исходящие сообщения Autopilot передаются через `Dependencies::on_console_message`.

### События

Фактический тип события команды определяется `loop/event.hpp`. На уровне интеграции обработка должна сводиться к вызовам:

```cpp
if (command == "/start") {
    autopilot.on_start();
} else if (command == "/disband") {
    autopilot.on_disband();
} else if (command == "/status") {
    print_status(autopilot, registry, dispatcher);
}
```

### Wiring в `main.cpp` / `create_command.cpp`

Ниже — схема связей, а не готовый фрагмент для копирования: точные конструкторы и порядок создания зависят от wiring приложения.

```cpp
AutopilotConfig config;
config.model_path = opts.model_path;
config.engine_executable = "llama-server";
config.engine_port = 8081;

Autopilot::Dependencies dependencies;
dependencies.loop = &loop;
dependencies.registry = &registry;
dependencies.dispatcher = &chat_dispatcher;
dependencies.engine = &engine;
dependencies.timers = &timers;
dependencies.on_console_message = console_writer_callback;
dependencies.placement_probe = placement_probe;
dependencies.on_shutdown = shutdown_callback;

Autopilot autopilot{config, std::move(dependencies)};
```

Все зависимости должны жить дольше `Autopilot`. Создание, запуск и остановка компонентов должны выполняться в согласованном жизненном цикле приложения.

### Что должен делать `console`

| Команда / событие | Действие интеграционного слоя | Вызов Autopilot |
|---|---|---|
| `/start` | Передать команду в обработчик EventLoop | `on_start()` |
| `/status` | Собрать состояние Autopilot, Registry и Dispatcher | Только read-only observers и snapshots |
| `/disband` | Передать команду в обработчик EventLoop | `on_disband()` |
| EOF stdin | Запросить штатное завершение приложения | По политике lifecycle приложения; не подменять им `on_disband()` без согласования требований |
| Неизвестная команда | Вывести сообщение об ошибке | Не вызывает Autopilot |

### Что Autopilot передаёт в console

Тексты уведомлений формируются Autopilot и передаются через `on_console_message`. Callback должен безопасно доставить строку в подсистему вывода; сам Autopilot не обращается к `std::cout`.

К основным сообщениям относятся:

| Событие | Смысл сообщения |
|---|---|
| Начало `/start` | Начался базовый замер одного ПК или новая попытка развёртывания. |
| Завершение S1 | Результат базового замера и, при необходимости, выбранный режим загрузки. |
| Модель готова | Развёртывание завершено, доступна пробная скорость генерации. |
| Повторный `/start` в `Ready` | Модель уже запущена. |
| Потеря узла | Узел недоступен; состав/раскладка пересчитываются либо развёртывание отменяется. |
| Нехватка памяти | Требуемая и доступная память роя. |
| Ошибка проверки/пробной генерации | Причина, по которой развёртывание отменено. |
| `/disband` | Роспуск завершён; недоступные узлы могут быть отдельно отмечены как не получившие уведомление. |

## Тесты

В репозитории имеются unit- и integration-тесты Autopilot. Их актуальный набор находится в каталогах `tests/` соответствующих модулей. Тестирование исправления очистки удалённых RPC в рамках этой документационной актуализации не выполнялось; расширение и отдельный прогон тестов оставлены для следующей задачи.

CMake-цель модуля: `swarm_autopilot`, алиас `swarm::autopilot`.
