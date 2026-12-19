Эмулятор llama-server, который слушает HTTP на заданном порту и отвечает на те же запросы, что использует адаптер движка, по выбранному сценарию

```bash
python3 tests/integration/engine_emulator/engine.py --port 8081 --scenario normal
```

```bash
base=http://127.0.0.1:8081
curl -i "$base/health"
curl -sS --json '{"messages":[{"role":"user","content":"Привет"}]}' "$base/apply-template"
curl -sS --json '{"content":"раз два","add_special":false}' "$base/tokenize"
curl -sSN --json '{"prompt":"раз два","stream":true,"n_predict":8}' "$base/completion"
```

# Флаги

| `--scenario`    | Поведение                                                                                                   |
| --------------- | ----------------------------------------------------------------------------------------------------------- |
| `normal`        | Отдаёт K фрагментов и финальную статистику. Досрочное закрытие соединения освобождает слот                  |
| `slow_load`     | `normal` + 10 с задержки при загрузке                                                                       |
| `never_ready`   | Вся в процессе запуска. То есть, HTTP 503 на всё                                                            |
| `crash_after_k` | Отдаёт K фрагментов и exit(1)                                                                               |
| `hang`          | Отдаёт K фрагментов, затем держит поток и слот открытыми в тишине до разрыва                                |
| `ignore_cancel` | После разрыва продолжает отсчитывать фрагменты с заданной задержкой. До завершения слот занят               |
| `oom_exit`      | Отправляет на себя SIGKILL (shell 137) при первом запросе и по cgroup увеличивает `memory.events:oom_kill`. |

- `--port` указывает порт для запуска, можно передать `0` и будет выбран случайный - 8081
- `--load-seconds N` задаёт задержку готовности - 0,2 с
- `--chunks K` кол-во чанков (кусочных ответов) - 4
- `--chunk-delay S` — время перед каждым чанком - 0,1 с
- `-lv`/`--log-verbosity`/`--verbose` и прочие флаги `llama-server` принимаются и игнорируются (совместимость с `LaunchConfig::build_args`)
- `--placement-mode` (`auto`/`none`/`cpu`/`incomplete`/`unknown_device`/`wrong_endpoint`/`range_mismatch`/`output_mismatch`/`parse_error`/`missing_node`/`extra_node`) и `--placement-layers N` управляют эмиссией диагностических строк раскладки в stderr; `--rpc`, `--tensor-split`, `-ngl` задают распределение по RPC-устройствам по формулам закреплённой ревизии `llama.cpp` (`n_layer_all + 1`, `act_gpu_layers`, `upper_bound` по нормализованному `tensor_split`); `--placement-extra-endpoint` добавляет endpoint для режима `extra_node`; `--noise-bytes N` добавляет шум для проверки дренажа pipe

# Отличия от HTTP API llama-server

- `/apply-template` использует фиксированный шаблон. `/tokenize` считает слова или берёт длину из `--input-tokens` и возвращает условные ID. Параметр `with_pieces` игнорируется.
- Для генерации доступен только `/completion` с `stream: true`. Запрос без стриминга получает HTTP 400, а `/v1/chat/completions` после загрузки — HTTP 404.
- Текст ответа задан заранее (` фрагмент1`, ` фрагмент2`, …). В финальном событии опущены не отправляются все поля.
- Контекст фиксирован на 8192 токенах. У эмулятора один слот, а `/slots` возвращает только `id`, `n_ctx` и `is_processing`.

# Источники

- [HTTP API llama-server](https://github.com/ggml-org/llama.cpp/blob/cd959bae99ff4bed22bef2604f45241c09bbb8c8/tools/server/README.md)
- [Эксперимент #19169](../../../experiments/2.1-llama-api/README.md)
