# Сборка moe-swarm

## Требования и подготовка

Команды ниже предназначены для Ubuntu 24.04 и Ubuntu 24.04 в WSL2.
В WSL2 выполняйте их внутри Ubuntu; репозиторий лучше разместить в Linux
файловой системе, например `~/src/moe-swarm`.

Требуются CMake 3.23+, компилятор C++20, Ninja, Python 3 и Conan 2.
Установите инструменты и Conan в виртуальное окружение:

```bash
sudo apt-get update
sudo apt-get install -y build-essential cmake ninja-build git ca-certificates \
  python3 python3-venv libssl-dev ccache clang-14 clang-format-14 clang-tidy-14
python3 -m venv .venv
source .venv/bin/activate
python -m pip install 'conan==2.34.0' 'cmake==3.31.6'
conan profile path default >/dev/null 2>&1 || conan profile detect
```

В новом терминале снова активируйте окружение: `source .venv/bin/activate`.
Все последующие команды выполняются из корня репозитория.

Conan создаёт `CMakeUserPresets.json` с версией формата 4, поэтому нужен
CMake 3.23 или новее. Для `Build` CI берёт CMake из Ubuntu 26.04.
Для `Lint` используется CMake 3.31.6, поскольку системного CMake 3.22
из Ubuntu 22.04 недостаточно для этих пресетов.

## Сборка как в CI

Пресет `ci` собирает Release, включает тесты, `ccache` и
`SWARM_WERROR=ON`: предупреждения `-Wall -Wextra -Wpedantic` считаются ошибками.
В самом пресете llama.cpp отключена. При ручном запуске GitHub Actions
задание GCC включает её и создаёт артефакт `swarm-gcc-runtime`.
Обычные артефакты `swarm-gcc` и `swarm-clang` нужны для проверки сборки
и не содержат серверов. Сборка веб-чата описана в [ui](../ui/README.md).

```bash
conan install . -of=build/conan -s build_type=Release \
  -s compiler.cppstd=20 --build=missing
cmake --preset ci
cmake --build --preset ci --parallel 2
./build/bin/swarm --version
ctest --preset ci
ccache --show-stats
```

Исполняемый файл: `build/bin/swarm`. Тесты: `build/bin/tests/`.
`ctest --preset ci` выводит ошибки тестов и завершает работу с ошибкой,
если тестов нет.

## Командная строка `swarm`

```bash
./build/bin/swarm --version
./build/bin/swarm --help
./build/bin/swarm create --help
./build/bin/swarm join --help
```

Команды:

| Команда | Назначение |
|---|---|
| `swarm create --model <путь> --memory <ГБ> [--port <порт>]` | Создать рой (порт по умолчанию 1042) |
| `swarm join <IPv4:порт> --memory <ГБ>` | Подключиться к рою (валидация параметров и лимит памяти) |
| `swarm --version`, `-v` | Вывести версию сборки |
| `swarm --help`, `-h` | Вывести справку |

Успешные команды, справка и версия завершаются с кодом 0; ошибки параметров,
занятый порт и ошибки ограничения памяти — с кодом 1. После успешного
`swarm create` инициатор печатает `Рой создан. Адрес: {ip}:{port}` и
обслуживает HTTP API на этом адресе; `/disband`, EOF на stdin и сигналы
`SIGINT`/`SIGTERM` останавливают процесс.

Вспомогательная команда `swarm model-profile` описана ниже.

## Запуск профилировщика GGUF

После сборки в Ubuntu или Ubuntu в WSL2 выполните из корня репозитория:

```bash
./build/bin/swarm model-profile /path/to/model.gguf --tensors
```

Команда читает заголовок GGUF, показывает описания тензоров, размеры весов
и KV по слоям. Сами веса не загружаются. Контекст по умолчанию — 8192 токена,
KV рассчитывается для F16. Расчёт доступен в сборке `ci` с отключённой llama.cpp.

**Через CLI раскладка задаётся текстовым файлом**, например `placement.txt`.
Создайте его в корне репозитория:

```text
# имя первый_слой конец_слоёв буферы обвязка лимит внеблочные_тензоры
pc1 0 24 268435456 134217728 17179869184 token_embd.weight
pc2 24 48 268435456 134217728 17179869184 output.weight output_norm.weight
```

Одна строка описывает один узел. Диапазон слоёв задаётся как `[first, end)`:
`pc1` получает слои 0–23, `pc2` — 24–47. Пример рассчитан на модель из
48 слоёв. После лимита перечисляются внеблочные тензоры узла; их имена
и полный список нужно взять из вывода `--tensors` для вашего GGUF.

Буферы, обвязка и лимит задаются **в байтах**. В примере на каждом узле:
256 MiB буферов, 128 MiB обвязки, лимит 16 GiB. Эти параметры задаёт
пользователь; профилировщик не определяет их автоматически.

Построить таблицу памяти для этой раскладки:

```bash
./build/bin/swarm model-profile /path/to/model.gguf --placement placement.txt
```

По каждому узлу выводятся веса слоёв, внеблочные веса, KV, буферы движка,
обвязка, итог, лимит и признак `fits`. Таблица узлов выводится в MiB.
Для точных значений в байтах добавьте `--bytes`:

```bash
./build/bin/swarm model-profile /path/to/model.gguf --placement placement.txt --bytes
```

Дополнительные параметры: `--context N` меняет длину контекста;
`--header-only --tensors` показывает только заголовок и тензоры без
построения RAM-профиля. `--header-only` не совмещается с `--placement`.

Описание реализации всех пяти пунктов задачи #19178:
[GGUF и оценка памяти](gguf/README.md).

## Debug и Release с llama.cpp

В пресетах `debug` и `release` сборка llama.cpp включена по умолчанию.
Для полного комплекта с чатом установите Node.js 24.x и выполните

```bash
git submodule update --init --recursive
(cd ui && npm ci && npm run build)
export CMAKE_BUILD_PARALLEL_LEVEL=2
```

Debug:

```bash
conan install . -of=build/conan -s build_type=Debug \
  -s compiler.cppstd=20 --build=missing
cmake --preset debug -DSWARM_BUILD_LLAMA=ON -DSWARM_REQUIRE_UI=ON \
  -DCMAKE_CXX_COMPILER_LAUNCHER=ccache -DCMAKE_C_COMPILER_LAUNCHER=ccache
cmake --build --preset debug --parallel 2
ctest --preset debug
```

Release:

```bash
conan install . -of=build/conan -s build_type=Release \
  -s compiler.cppstd=20 --build=missing
cmake --preset release -DSWARM_BUILD_LLAMA=ON -DSWARM_REQUIRE_UI=ON \
  -DCMAKE_CXX_COMPILER_LAUNCHER=ccache -DCMAKE_C_COMPILER_LAUNCHER=ccache
cmake --build --preset release --parallel 2
ctest --preset release
cmake --install build --prefix "$HOME/moe-swarm"
```

Для запуска скопируйте весь каталог `bin` с сохранением символьных ссылок.
Оба сервера, модули CPU и RPC, утилита запуска и чат должны оставаться рядом
со `swarm`. Для установки выбирайте пустой каталог. Из дерева сборки Swarm
сам найдёт серверы в `build/llama_cpp_build/bin`. Переменная `SWARM_RPC_DIR`
явно задаёт альтернативный каталог RPC-сервера и его библиотек.

Тест `swarm-runtime-package` проверяет распаковку, загрузку модулей и запуск
утилит без модели. Для проверок cgroup в пользовательской сессии systemd
можно выполнить полный набор с конечным лимитом памяти

```bash
systemd-run --user --scope --collect -p MemoryMax=2G -p MemorySwapMax=0 \
  -p OOMPolicy=continue ctest --preset release
```

Пресеты используют общий каталог `build/`. При смене компилятора создайте
чистый каталог сборки и заново выполните `conan profile detect --force` с нужными
`CC` и `CXX`. При смене конфигурации заново выполните соответствующий
`conan install` и конфигурацию CMake.

| Опция CMake | По умолчанию | Назначение |
|---|---|---|
| `SWARM_WERROR` | `OFF` (в пресетах `ON`) | Предупреждения как ошибки |
| `SWARM_BUILD_TESTS` | `ON` | Сборка тестов |
| `SWARM_BUILD_LLAMA` | `ON` (в `ci` — `OFF`) | Сборка инструментов llama.cpp |
| `SWARM_REQUIRE_UI` | `OFF` | Остановить сборку и установку, если нет готового чата |

llama.cpp собирается через `ExternalProject` в `build/llama_cpp_build`.
Сохраняйте `build/` для повторных локальных сборок. Переданные выше параметры
launcher включают `ccache` также для C и C++ файлов llama.cpp; кэш сохраняется
и при пересоздании каталога сборки.

## Форматирование и статический анализ

CI использует clang-format 14 и clang-tidy 14. Стиль в `.clang-format`:
Google, отступ 4 пробела, ограничение строки 120 символов.

Проверка форматирования исходников и заголовков проекта:

```bash
git ls-files -z -- 'src/*.cpp' 'src/*.cc' 'src/*.cxx' \
  'src/*.h' 'src/*.hh' 'src/*.hpp' 'src/*.hxx' \
  'tests/*.cpp' 'tests/*.cc' 'tests/*.cxx' \
  'tests/*.h' 'tests/*.hh' 'tests/*.hpp' 'tests/*.hxx' \
  | xargs -0 -r clang-format-14 --dry-run --Werror --style=file
```

Исправление отдельного файла: `clang-format-14 -i src/main.cpp`.

Для clang-tidy нужна база `build/compile_commands.json`, которую создаёт
`cmake --preset ci`. Проверки берутся из `.clang-tidy`, все обнаруженные
предупреждения завершают проверку с ошибкой:

```bash
git ls-files -z -- 'src/*.cpp' 'src/*.cc' 'src/*.cxx' \
  'tests/*.cpp' 'tests/*.cc' 'tests/*.cxx' \
  | xargs -0 -r clang-tidy-14 -p build --warnings-as-errors='*'
```

## GitHub Actions

[Запуски CI](https://github.com/Yusko42/moe-swarm/actions/workflows/ci.yml),
[workflow](../.github/workflows/ci.yml).

CI запускается на каждый push в любую ветку, включая `dev` и `main`, и на
открытие, обновление или повторное открытие pull request. Также доступен ручной запуск.
- `Build (gcc)` и `Build (clang)` выполняются в контейнере Ubuntu 26.04.
  Системные инструменты ставятся через `apt`, библиотеки через Conan.
  После сборки по пресету `ci` запускаются `swarm --version` и `ctest --preset ci`.
- `Build UI` использует Node.js 24 и выполняет `npm ci` и `npm run build`
  в каталоге `ui/`. Пока отсутствует `ui/package.json`, причина пропуска
  отображается в сводке задачи.
- `Lint` использует контейнер Ubuntu 22.04 для проверки clang-format 14
  и clang-tidy 14 для файлов из `src/` и `tests/`.
- Артефакты `swarm-gcc` и `swarm-clang` содержат исполняемый файл `swarm`
  и хранятся 14 дней. После распаковки в Linux может потребоваться `chmod +x swarm`.

После checkout каталог `$GITHUB_WORKSPACE` добавляется в Git `safe.directory`,
чтобы команды Git работали внутри контейнера при другом владельце файлов.

Кэши Conan и ccache разделены по компиляторам. Кэш ccache переиспользуется
между коммитами; статистика видна в шаге `Show compiler cache statistics`.
llama.cpp в CI не загружается и не собирается. Модели и пользовательские
секреты не используются; workflow имеет только разрешение `contents: read`.

Проверки с намеренными ошибками выполняются в отдельной временной ветке:
ошибка компиляции или предупреждение должны уронить сборку, нарушение
форматирования — задачу `Lint`. После push успешный запуск можно открыть
по ссылке выше и скопировать его постоянную ссылку из GitHub Actions.
