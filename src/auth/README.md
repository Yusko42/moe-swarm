# auth

Токены сессий узлов и SHA-256 бинарников движка

CMake и namespace: `swarm::auth`

- `AuthSessionStore`: `issue()` выдача токена, `bind()` привязка соединения,
  `validate()` проверка запроса, `revoke()` / `clear()` отзыв сессий.
- `sha256()` / `sha256_file()` хэш данных или файла; `sha256_hex()` строка хэша.

Токен постоянен до повторной выдачи или отзыва;
после этого прежние привязки недействительны. Сессии хранятся только в памяти.
Подключение к HTTP-обработчикам и сверка хэшей при join пока не реализованы.

Ошибки получения случайных байтов и чтения файлов `std::runtime_error`

SHA-256: [PicoSHA2 v1.0.1](https://github.com/okdshin/PicoSHA2/tree/161cb3fc4170fa7a3eca9e582cebd27cc4d1fe29), без изменений. Лицензия MIT: [LICENSE](vendor/picosha2/LICENSE).

Проверки: `ctest --test-dir build -R Auth --output-on-failure`.
