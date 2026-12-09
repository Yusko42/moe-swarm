# Модуль swarm::net

## Ответственность

Общий транспортный слой роя: HTTP/1.1-сервер и клиент на Boost.Asio/Boost.Beast, SSE-кодек и потоковая передача событий, тайм-ауты, лимиты и классы обслуживания. Модуль не знает доменных типов, JSON-схем и кодов ошибок приложения: он передаёт байты, заголовки и статусы, а семантику `/api/v1/...` реализуют `initiator/http` и `initiator/dispatcher`.

Текущий состав:

- базовые типы: `NetErrc`, `Endpoint`, `Headers`, `Request`, `Response`, `HttpMethod`;
- маршрутизатор с параметрами пути и приоритетом статических сегментов;
- SSE-кодек и серверный `SseStream` с очередью, пингом и обнаружением обрыва;
- HTTP/1.1-сервер с лимитами, keep-alive, chunked, SSE и graceful shutdown;
- HTTP/1.1-клиент с пулом соединений, тайм-аутами, отменой и потоковым ответом;
- утилиты: `probe_listen_port`, `RateLimiter`, `same_subnet`, `TCP_NODELAY`, DSCP.

## Контракт

### Заголовки

| Заголовок | Для чего нужен |
|---|---|
| `net/error.hpp` | Определяет `NetErrc` и категорию `std::error_code`, а также `from_boost`. Подключайте его, когда нужно обработать тайм-аут, обрыв, отмену или ошибку порта. |
| `net/endpoint.hpp` | Разбирает и форматирует `IPv4:port`, проверяет допустимый порт. Нужен для адресов инициатора, соседей и локального сервера. |
| `net/interfaces.hpp` | Перечисляет IPv4-интерфейсы, выбирает LAN-адрес и сравнивает адреса с учётом маски. Нужен для привязки к интерфейсу и проверки подсети. |
| `net/socket_options.hpp` | Применяет `TCP_NODELAY`, DSCP и режимы повторного использования адреса к сокетам. Нужен для класса обслуживания и проверки занятости порта. |
| `net/http_types.hpp` | Содержит общие `Headers`, `Request`, `Response`, `HttpMethod`. Используется и сервером, и клиентом. |
| `net/router.hpp` | Сопоставляет метод и путь с шаблоном `{name}`, декодирует путь. Сервер использует его для выбора обработчика. |
| `net/sse.hpp` | Кодирует и инкрементально разбирает SSE-кадры без сетевого ввода-вывода. Нужен для тестов и клиентского чтения событий. |
| `net/sse_stream.hpp` | Серверный SSE-поток: очередь кадров, пинг, backpressure, `on_disconnect`. Используется внутри `ResponseWriter::start_sse`. |
| `net/http_server.hpp` | HTTP-сервер, конфигурация, маршруты, `ResponseWriter` и статистика. Точка входа для плоскости управления и чата. |
| `net/http_client.hpp` | HTTP-клиент, пул соединений, `ResponseStream`, `probe_listen_port`. Используется агентом и адаптером движка. |
| `net/rate_limiter.hpp` | Token bucket для ограничения частоты `join` и `heartbeat`. |

### Основные функции

```cpp
std::error_code make_error_code(NetErrc) noexcept;
std::error_code from_boost(const boost::system::error_code&) noexcept;

std::optional<Endpoint> parse_endpoint(std::string_view text);
std::optional<std::string> percent_decode_path(std::string_view raw_path);
std::optional<boost::asio::ip::address_v4> detect_lan_address();
bool same_subnet(address_v4 lhs, address_v4 rhs, address_v4 netmask);
std::error_code probe_listen_port(const Endpoint&);

std::string encode(const SseEvent&);                       // throws std::invalid_argument
std::string encode_comment(std::string_view);
std::error_code encode_event(const SseEvent&, std::string& out, SseLimits = {});
std::error_code SseParser::feed(std::string_view bytes);
bool SseParser::next(SseEvent& out, std::error_code& ec);

void HttpServer::bind();
void HttpServer::start();
asio::awaitable<void> HttpServer::stop();
asio::awaitable<Response> HttpClient::request(const Endpoint&, const Request&, const RequestOptions& = {});
asio::awaitable<ResponseStream> HttpClient::stream(const Endpoint&, const Request&, const RequestOptions& = {});
```

### Поведение сервера

- Поддерживаются HTTP/1.1; HTTP/1.0 всегда закрывает соединение.
- Тело ≤ 1 МиБ, заголовки ≤ 16 КиБ и ≤ 100 полей, соединений ≤ 64, SSE-потоков ≤ 32.
- Ответы `400`, `404`, `405`, `408`, `413`, `417`, `431`, `500`, `503`, `505` формируются сервером.
- Keep-alive сохраняется до лимита запросов на соединение; idle-соединение закрывается по тайм-ауту.
- `ResponseWriter::send` — буферизованный ответ с `Content-Length`; `start_chunked`/`write_chunk`/`end_chunked` — chunked; `start_sse` — `text/event-stream`.
- SSE-кадры проходят через одну очередь и одного писателя; пинг — комментарий `: ping` каждые 10 с (настраивается).
- Обрыв клиента обнаруживается отдельным чтением сокета; вызывается `SseOptions::on_disconnect`.
- Переполнение очереди SSE закрывает поток и вызывает `on_disconnect`.
- Слот SSE освобождается ровно один раз на всех путях: нормальное закрытие, исключение обработчика, ошибка записи заголовков, обрыв и `stop()`.
- `stop()` закрывает acceptor, ждёт завершения активных запросов не дольше `shutdown_drain` (2 с), затем закрывает сокеты.

### Поведение клиента

- Пул соединений по `(host, port, ServiceClass)`, не более 4 активных и 2 idle на endpoint.
- Отдельные классы обслуживания: `control` (CS6, keep-alive), `interactive` (EF), `bulk`.
- `connect_timeout` и `response_timeout` берутся из `ClientConfig`, если `RequestOptions` не переопределяет их для конкретного запроса.
- `request()` и `stream()` пропускают промежуточные ответы `1xx`; `101 Switching Protocols` завершается `NetErrc::unsupported_version`.
- `ResponseStream` читает тело частями; `close()` аварийно закрывает соединение.
- Отмена через `RequestOptions::cancel` (`asio::cancellation_slot`) прерывает подключение, запись, ожидание заголовков и `ResponseStream::read_chunk()` с `NetErrc::cancelled`. Сигнал отмены должен жить, пока жив поток и его чтения.
- Тайм-ауты и обрывы маппятся на `NetErrc` через `from_boost`; `http::error::body_limit`/`header_limit` дают `body_too_large`/`header_too_large`.
- `probe_listen_port` проверяет занятость порта до `systemd-run`.

### Ошибки

| Код | Когда возникает | Реакция |
|---|---|---|
| `NetErrc::invalid_argument` | CR/LF/NUL в заголовке, неверный endpoint, неподдерживаемый метод | `std::invalid_argument` / `400` |
| `NetErrc::timeout` | истёк дедлайн подключения, чтения или записи | закрыть соединение; вызывающий решает о повторе |
| `NetErrc::closed` | EOF, reset, broken pipe | завершить запрос/сессию |
| `NetErrc::cancelled` | `operation_aborted`, отмена через слот | вернуть управление вызывающему |
| `NetErrc::body_too_large` / `header_too_large` | превышены лимиты Beast | `413` / `431` |
| `NetErrc::address_in_use` | занятый порт при `bind`/`probe` | сообщение «Порт … занят» |
| `NetErrc::too_many_connections` | превышен лимит SSE-потоков | `503` |
| `NetErrc::sse_too_large` | строка/событие SSE больше лимита | закрыть поток |
| `NetErrc::backpressure_overflow` | очередь SSE переполнена | закрыть поток и отменить запрос |

### Зависимости

| Зависимость | Описание |
|---|---|
| `swarm::types` | `Bytes` |
| `Boost.Asio` / `Boost.Beast` 1.91.0 | Асинхронный ввод-вывод, HTTP/SSE-транспорт |

## Инварианты

- Все операции выполняются в потоке владельца `io_context`; модуль не создаёт потоков и не вызывает `io_context::run()`.
- Внутри модуля нет мьютексов; синхронизация не нужна по построению.
- `Router::match` принимает уже декодированный путь; `percent_decode_path` вызывается один раз на границе сервера.
- `SseParser` не валидирует UTF-8 и JSON; это делают потребители.
- `SseParser` сохраняет `last_event_id` между событиями; `retry` не сбрасывается пустой строкой.
- Соединение не возвращается в пул, если тело ответа прочитано не полностью.

## Примеры использования

### HTTP-сервер

```cpp
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/use_awaitable.hpp>

#include "net/http_server.hpp"

namespace asio = boost::asio;
using namespace swarm::net;

int main() {
    asio::io_context io;
    ServerConfig config;
    config.bind = {"127.0.0.1", 1042};

    HttpServer server{io, config};
    server.get("/api/v1/state",
               [](const Request&, ResponseWriter& writer) -> asio::awaitable<void> {
                   co_await writer.send(Response::json(R"({"state":"ready"})"));
               });

    server.bind();
    server.start();
    io.run();
}
```

Остановка сервера выполняется из корутины:

```cpp
co_await server.stop();
```

### HTTP-клиент

```cpp
#include "net/http_client.hpp"

namespace asio = boost::asio;
using namespace swarm::net;

asio::awaitable<void> fetch_state(HttpClient& client) {
    Request request;
    request.method = HttpMethod::Get;
    request.path = "/api/v1/state";

    const auto response = co_await client.request({"127.0.0.1", 1042}, request);
    // response.status, response.headers, response.body
}

asio::awaitable<void> send_chat(HttpClient& client) {
    Request request;
    request.method = HttpMethod::Post;
    request.path = "/api/v1/chat";
    request.headers.set("Content-Type", "application/json");
    request.body = R"({"request_id":"...","messages":[]})";

    RequestOptions options;
    options.service = ServiceClass::interactive;
    options.response_timeout = std::chrono::seconds{5};

    const auto response = co_await client.request({"127.0.0.1", 1042}, request, options);
    // 202 Accepted: response.body содержит events_url
}
```

Потоковый ответ движка читается частями:

```cpp
asio::awaitable<void> read_completion(HttpClient& client) {
    Request request;
    request.method = HttpMethod::Post;
    request.path = "/completion";
    request.headers.set("Content-Type", "application/json");
    request.body = R"({"prompt":"hello","stream":true})";

    auto stream = co_await client.stream({"127.0.0.1", 8081}, request);
    while (auto chunk = co_await stream.read_chunk()) {
        // разбор JSON-потока — в адаптере движка
    }
    stream.close();
}
```

### SSE

Серверная сторона:

```cpp
#include "net/http_server.hpp"

using namespace swarm::net;

server.get("/api/v1/chat/{request_id}/events",
           [](const Request& request, ResponseWriter& writer) -> boost::asio::awaitable<void> {
               SseOptions options;
               options.ping_interval = std::chrono::seconds{10};
               options.on_disconnect = [request_id = request.params.at("request_id")] {
                   // dispatcher отменяет активный запрос или удаляет его из очереди
               };

               auto stream = co_await writer.start_sse(options);
               const bool queued = stream->send_event(
                   SseEvent{request.params.at("request_id") + ":1", "token", R"({"text":"hello"})", std::nullopt});
               if (!queued) {
                   // очередь переполнена; поток будет закрыт и запрос отменён
               }
               co_await stream->close();
           });
```

Клиентская сторона:

```cpp
#include "net/http_client.hpp"
#include "net/sse.hpp"

using namespace swarm::net;

boost::asio::awaitable<void> read_events(HttpClient& client, const Request& request) {
    auto stream = co_await client.stream({"127.0.0.1", 1042}, request);

    SseParser parser;
    SseEvent event;
    std::error_code ec;
    while (auto chunk = co_await stream.read_chunk()) {
        if (parser.feed(*chunk)) {
            break;  // ошибка кадра
        }
        while (parser.next(event, ec)) {
            // event.event == "token"; event.data — JSON-полезная нагрузка
        }
    }
    stream.close();
}
```
