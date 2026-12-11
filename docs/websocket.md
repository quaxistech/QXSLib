# QXS::websocket — асинхронный WebSocket Client

## Назначение и зависимости

Клиент RFC 6455 поверх TCP (`ws`) или TLS (`wss`). HTTP upgrade — HTTP/1.1,
не HTTP/2 Extended CONNECT и не HTTP/3. Используются Boost.Beast, Boost.Asio,
OpenSSL и существующий QXS::net. Beast — header-only. QXS::http, libcurl,
JSON, Config и Log не являются зависимостями этого модуля.

```cmake
set(QXSLIB_BUILD_NET ON)
set(QXSLIB_BUILD_WEBSOCKET ON)
add_subdirectory(path/to/QXSLib)
target_link_libraries(application PRIVATE QXS::websocket)
```

При самостоятельной сборке компонент включён по умолчанию. При подключении
как зависимости его включают явно. WEBSOCKET=ON при NET=OFF — ошибка
конфигурации; родительские настройки не изменяются автоматически.

## Время жизни, executor и потокобезопасность

Client — фабрика/контекст подключений, а не сокет. Connection — владеющий
handle одного логического подключения с возможностью реконнекта. Каждый
Client имеет общий strand, DnsResolver с общим admission, неизменяемый TLS
context и ограниченную таблицу слабых ссылок на подключения. Не создаётся
ни поток на сокет, ни поток на сообщение. Приложение предоставляет Asio
executor и может запускать io_context::run() на нескольких потоках.

Все операции Beast, SSL и TCP, состояния попыток, таймеры, а также callbacks
одного Client сериализуются на этом strand. Несколько Client могут использовать
один io_context с разными strand. Это осознанная граница масштабирования:
если обработчики одного Client слишком тяжёлые, их необходимо вынести из
сетевого strand либо использовать несколько контекстов. Системный Asio DNS
может использовать собственные внутренние фоновые потоки.

Client::connect, Connection::send/close/abort/statistics и Client::shutdown
можно вызывать конкурентно при живых публичных объектах. Уничтожение самого
публичного объекта конкурентно с вызовом его метода не поддерживается (это
обычное требование C++ к lifetime объектов). Callback может вызвать send,
close, abort, shutdown, но не должен ждать будущего callback, блокировать
сетевой strand, делать длительный анализ или синхронное I/O. Callback может
получить результат ещё до возврата admission из другого потока, но никогда
не вызывается inline на стеке вызвавшего admission потока.

Один Client владеет фиксированным числом слотов. Слот Connection удерживается
до уничтожения State, включая поздние I/O handlers. Закрытое, но всё ещё
удерживаемое Connection тоже занимает слот. После `stopped` удалите handle,
если хотите освободить слот. Слот не освобождается раньше физического
завершения transport completions. DnsResolver самостоятельно удерживает свой
DNS admission до фактического освобождения внутренних DNS-ресурсов.

### Правильный shutdown

1. Прекратить выдавать новые команды приложения.
2. Вызвать close() для graceful WebSocket close нужных подключений; дождаться
   stopped event. Для немедленной отмены использовать abort()/shutdown().
3. Уничтожить Connection handles, затем Client. Деструкторы запрашивают abort,
   но не блокируют executor ожиданием самого себя.
4. Освободить work guard; продолжать io_context::run() до полного drain.
5. Join внешних потоков; только после этого уничтожить io_context.

Нельзя использовать io_context::stop() вместо drain: это прерывает обработку
очереди и оставляет ожидающие callbacks. Executor/его execution_context должен
жить дольше всех Client, Connection, DNS и transport completions. Системный
getaddrinfo может зависнуть и не допускает гарантированной физической отмены:
логическое завершение происходит по stop/deadline, но полный drain может
ожидать освобождения фонового системного resolver. Не уничтожайте executor
с активными операциями и не ждите join из его собственного callback.

Если post() отказал при запросе отмены (например, из-за недостатка памяти),
флаг отмены сохраняется, close()/abort() возвращают код ошибки, следующее
I/O/таймер обнаружит флаг. shutdown()/деструктор не выбрасывают исключений и
запрашивают остановку best effort. При аварийном завершении процесса, отказе
executor или катастрофическом OOM нельзя обещать доставку всех callbacks.
Пользовательские destructors должны быть noexcept. Исключения из нашего
инициирования операций и callbacks переводятся в ошибки, но нельзя обещать
перехват всех внутренних исключений сторонней библиотеки или самого executor.

## Подключение и события

Request владеет URL, EndpointPolicy, headers, одним необязательным subprotocol.
Client::connect возвращает Result<unique_ptr<Connection>>: успех означает
принятую логическую операцию; отказ означает отсутствие callbacks. Это не
подтверждение успешного DNS, TCP, TLS или upgrade. Первый connect_timeout
начинается при connect() и охватывает очередь executor и все стадии. Каждый
реконнект получает собственный новый абсолютный deadline, backoff перед ним
не входит в этот deadline.

Handlers::event получает:

- connecting — начало попытки, generation > 0;
- open — проверенный WebSocket upgrade завершён;
- disconnected — попытка закончена и её transport I/O освобождены;
- stopped — терминальное состояние логического подключения, новых попыток нет.

При отмене до первой попытки возможно только stopped с generation=0. При
отмене во время backoff не дублируется disconnected предыдущей попытки.
Generation увеличивается при каждой попытке (включая неуспешную); это
идентификатор поколения в рамках одного Connection, не глобальный ID.
При `open` приложение заново выполняет авторизацию и подписки, если это нужно
поставщику. Перенос прикладного состояния библиотека не делает.

Event содержит Stage, std::error_code, числовой peer close code, HTTP status
upgrade (0 означает неизвестно), will_reconnect и retry_after. will_reconnect
показывает намерение на момент уведомления; последующий stop/callback failure
может отменить запланированную попытку. HTTP response body и произвольный
close reason не включаются в диагностику. HTTP status сохраняется только
если Beast вернул разобранный ответ; это не REST HTTP client.

Поддерживаются ws и wss. `parse_url` отклоняет неоднозначный URL, userinfo,
fragment, неправильный порт, управляющие байты и т. п. Target передаётся
Beast без декодирования или изменения порядка query. Доверенная политика
создаётся только из доверенной конфигурации, не из недоверенного URL.
Default — публичный WSS на стандартном порту. Plaintext требует явного
разрешения. Дополнительные заголовки для plaintext запрещены; это не делает
plaintext защищённым, тело сообщений и query остаются открытыми.

### DNS, TLS и upgrade

Для каждой попытки заново выполняются DNS и EndpointPolicy. При смешанном
ответе, где хотя бы один адрес запрещён, отклоняется весь ответ. TCP connect
перебирает только утверждённые endpoints и не разрешает hostname повторно.
Перед TLS и HTTP upgrade проверяется фактический remote_endpoint. URL hostname
остаётся источником Host и TLS identity; IP literal обрабатывается отдельно.
Не используются proxy, environment proxy, HTTP CONNECT, HSTS, Alt-Svc или
автоматические HTTP redirects. Новое поколение — новый socket и SSL stream.

Проверка TLS использует `create_client_tls_context`, `configure_client_tls`,
`check_tls_peer` из Net. TLS >= 1.2, проверка цепочки, DNS SAN/IP SAN, без CN
fallback и partial wildcard, без renegotiation/compression. SNI для DNS имени.
Системные CA и/или доверенный PEM bundle выбираются в Options::tls. TLS trust
scope — один Client; для другого CA bundle создаётся отдельный Client.
SSL session cache выключен; клиент не устанавливает сохранённые SSL sessions
и не использует early data. Изменение CA требует создания нового контекста.
Содержимое trust store/системного окружения должно быть доверенным.

Дополнительные handshake headers: не более 64, суммарно не более 8192 байт
(с условным `name: value\r\n`), имя <= 256, значение <= 4096. Имена — HTTP token,
значения без C0/DEL; дубликаты имён (ASCII case-insensitive) запрещены.
Host, Connection, Upgrade, Sec-WebSocket-*, Content-Length, Transfer-Encoding,
Expect, Trailer, TE, Keep-Alive, Proxy-* (Proxy-Authorization/Proxy-Connection)
не переопределяются. Beast генерирует Sec-WebSocket-Key, Upgrade и masking.
Криптографически стойкий PRNG включён. Если запрошен один subprotocol, сервер
обязан выбрать ровно его; незапрошенный subprotocol или extension отклоняется.
Per-message deflate отключён на уровне шаблона, никаких decompression bombs.

В Boost.Beast 1.83 и 1.90 `async_handshake` использует HTTP response_parser
с default header limit 8192 и response body limit 8 MiB. Эти лимиты не являются
публично настраиваемыми параметрами WebSocket handshake. Входящая HTTP ошибка
может временно занять этот объём до завершения парсера. Мы учитываем его в
оценке ресурсного бюджета; не подменяем handshake собственной реализацией.

EndpointPolicy не гарантирует безопасность маршрутизации ОС/сетевой
инфраструктуры и не защищает от всех форм SSRF в доверенной конфигурации.
Дополнительные egress controls могут обеспечиваться приложением/системой.
Не логировать полный URL, headers, raw messages, секреты и private close reason.

## Сообщения и backpressure

Message::data — владеющая std::string, сохраняет нулевые байты. `text=true`
означает UTF-8 (проверяется до admission); false — бинарный message. Пустое
сообщение допустимо. Beast собирает fragmented frames, проверяет входящий
UTF-8, автоматически обрабатывает control frames. Отдельные TCP packets или
части WebSocket messages не передаются приложению.

Connection::send(generation, message, deadline, callback, stop_token):

- admission отклоняется, если поколение не открыто или перестало принимать
  сообщения, превышены limits, deadline уже истёк, token уже отменён или
  входные данные некорректны. Callback не вызывается;
- успех admission означает принятую запись; завершение сообщает SendResult;
- в очереди FIFO ожидают только сообщения текущего поколения; один активный
  async_write и один async_read одновременно. Встроенные control writes Beast
  сериализуются самим Beast. Пользовательские write и close не пересекаются;
- per-message stop/deadline применяется и к ожидающим, и к активным сообщениям.
  Отмена/истечение ожидающего сообщения возвращает not_sent и не закрывает
  другие операции. Если write уже начат, безопасно прервать часть кадра и
  продолжить тот же stream нельзя: весь текущий транспорт аварийно закрывается;
- все ещё ожидающие записи получают not_sent с причиной завершения поколения.
  Активная запись при ошибке получает possibly_sent. Буфер и слот активной
  записи удерживаются до её физического completion. Ни одна запись не переносится
  в новое поколение автоматически.

Delivery::written означает только успешное завершение локальной операции
Beast write, не подтверждение получения, разбора или исполнения сервером.
Delivery::possibly_sent означает неизвестный исход после начала записи;
not_sent означает что запись не была инициирована. Ошибка транспорта и
отмена не доказывают, что удалённая команда не исполнилась. Exactly-once,
client order IDs, идемпотентность, подтверждения и reconciliation — прикладные
контракты (Gateway, биржевые adapters), не функция WebSocket транспорта.

Callback завершения принятой записи вызывается один раз при штатной работе
executor. Выделение памяти/ошибки initiation до фактического запуска могут
консервативно классифицироваться как possibly_sent. Send callbacks выполняются
без внутреннего mutex и могут отправить следующее сообщение. Если такой
callback или message callback выбрасывает исключение, текущее соединение
закрывается, автоматические реконнекты прекращаются, callback_errors растёт.
Если event callback выбросил исключение, он больше не вызывается (включая
stopped); терминальное состояние наблюдается через statistics(). Если ошибка
возникла при уже начатом закрытии, сохраняется исходная причина закрытия.

Receive callback вызывается на strand с владеющим Message; нет внутренней
неограниченной очереди входящих данных. Пока приложение обрабатывает callback,
оно не инициирует следующее чтение. Внутренние и kernel buffers ограничены
соответствующими библиотеками/ОС, TCP обеспечивает backpressure. Если
потребитель переносит данные в свою очередь, он обязан ограничить её сам.
Медленный callback задерживает heartbeat и обработку дедлайнов всего Client.

### Ограничения по умолчанию

| Параметр | Default |
|---|---:|
| Максимум Connection slots | 32 |
| Незавершённые DNS операции | 32 |
| Один входящий/исходящий message | 4 MiB |
| Принятые записи на Connection, включая active | 128 |
| Байты принятых записей, включая active | 4 MiB |
| Connect timeout | 10 s |
| Idle timeout | 30 s |
| Close timeout | 5 s |
| Стабильное соединение для сброса backoff | 60 s |
| Максимум reconnects на один нестабильный цикл | 5 |
| Backoff | 250 ms — 30 s, full jitter |

Допустимые настройки: connections 1..256, DNS 1..1024, message 1..16 MiB,
queue bytes 1..32 MiB, queue messages 1..4096, durations 1 ms..24 h,
max_reconnects 0..1000; backoff проверяет Net. Конфигурация дополнительно
ограничивает произведение `max_connections * (2 * max_message_bytes +
max_queue_bytes + 8 MiB)` величиной 1 GiB. Два message buffers учитывают
Beast flat_buffer и владеющую копию для callback; 8 MiB — response parser
upgrade. Лимиты являются логическим admission-бюджетом, не точным RSS cap:
allocator capacity, TLS/Beast internals, callbacks, DNS, kernel buffers и
внешние копии не учитываются полностью. До admission caller-owned input и
временные объекты producer относятся к памяти вызывающего потока. Никаких
неограниченных posts: producer wake объединяется в один ожидающий handler.

Statistics — согласованный snapshot под mutex: status/generation, count и
bytes ожидающих+активных записей, accepted/rejected/completed/written/failed,
received messages/bytes, reconnect attempts, callback errors. Накопительные
счётчики насыщаются на UINT64_MAX; переданный приложению Message больше не
относится к бюджету библиотеки. Получение snapshot не ждёт сетевого I/O.

## Heartbeat, реконнект, close

Beast idle_timeout + keep_alive_pings автоматически посылает protocol Ping
при простое, продолжает обрабатывать Pong и обнаруживает отсутствие входящей
активности. Это idle watchdog, а не обязательное подтверждение конкретного
Ping/Pong payload при непрерывном трафике. Уведомления о protocol control
frames не подменяют heartbeat приложения. Многие биржи требуют текстовый
`ping`/`pong` либо свой JSON heartbeat — реализуйте его через обычный send и
message callback в adapter с отдельным абсолютным таймером.

Reconnect: новый DNS, TCP, TLS, upgrade; новый stream, новый generation,
экспоненциальный Backoff из Net, jitter с собственным RNG; минимальная задержка
1 ms для предотвращения тесного цикла при full jitter. Нет автоматического
replay. Количество повторов ограничено max_reconnects, 0 отключает механизм.
Сброс счётчика после стабильной открытой сессии длительностью stable_after.
Повторяются TCP/системные DNS ошибки, connect timeout, abnormal read/write
failures; нормальный peer close 1000, политика Net, TLS verification/handshake
failure, отказ HTTP upgrade, subprotocol/extension mismatch, protocol violation,
message_too_big и пользовательские callback errors не повторяются автоматически.
Peer close 1001/1011/1012/1013 допускает реконнект в пределах установленного
бюджета. Приложение может самостоятельно принять решение о новом connect
после terminal event, например после получения новых credentials.

close() блокирует новое admission немедленно, отменяет ожидающие записи,
ждёт завершения активной записи в рамках её deadline и общего close_timeout,
затем выполняет WebSocket close handshake с кодом normal. Если ещё не было
open, отменяет DNS/TCP/TLS/upgrade или backoff. abort() закрывает socket и
отменяет I/O без handshake. Оба отключают дальнейшие reconnects. TCP close,
TLS close_notify, WebSocket close frame — разные операции; при ошибке или
истечении close timeout выполняется принудительное закрытие. Это не гарантия
сохранности прикладных данных на сервере.

## Пример использования

```cpp
#include <qxs/websocket/client.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/executor_work_guard.hpp>
#include <iostream>
#include <thread>

int main()
{
    namespace ws = qxs::websocket;
    namespace net = qxs::net;
    boost::asio::io_context io;
    auto guard = boost::asio::make_work_guard(io);
    auto client = ws::Client::create(io.get_executor());
    if (!client) return 1;

    // Здесь только пример публичного origin. Реальный адрес берётся
    // из доверенной конфигурации приложения. Не отправляем торговые команды.
    std::stop_source stop;
    auto connection = (*client)->connect(
        {"wss://example.com/", net::EndpointPolicy::public_only(), {}, {}},
        {
            [](ws::Event e)
            {
                if (e.error) std::cerr << e.error.category().name()
                                       << ':' << e.error.value() << '\n';
            },
            [](std::uint64_t generation, ws::Message message)
            {
                // Передача в ограниченную очередь приложения или быстрая
                // обработка; не выводим raw payload в общий журнал.
                static_cast<void>(generation);
                static_cast<void>(message);
            }
        }, stop.get_token());
    if (!connection) return 2;

    std::jthread worker([&] { io.run(); });
    // В реальном приложении получаем open event (generation) и передаём
    // команды из producer с собственными deadline, callback и stop_token.
    // Здесь сразу запрашиваем отмену, чтобы показать корректный lifetime.
    stop.request_stop();
    connection->reset();
    (*client)->shutdown();
    client->reset();
    guard.reset();
    worker.join();
    return 0;
}
```

Не копируйте данный пример как внешний сетевой тест: все автоматические
проверки работают только с локальными управляемыми fixtures. Для примеров
прикладных send см. `tests/unit/websocket_test.cpp`.

## Проверки и официальные источники

CTest: `qxslib.websocket_plain`, `qxslib.websocket_tls`,
`qxslib.websocket_dns`. Plain fixture проверяет реальные маскированные
client frames, fragmented messages, ping/pong, close, malformed responses,
UTF-8, лимиты, дедлайны, backpressure, несколько producer threads, callback
errors, поколение и отсутствие replay. TLS fixture генерирует временную CA,
DNS/IP SAN, wrong SAN и CN-only сертификаты и проверяет отсутствие HTTP
upgrade при отказе. DNS fixture использует существующий test-only
getaddrinfo interposition, два реальных TCP сервера и блокируемый resolver;
production library не содержит такой подмены. Нужны Python3 stdlib и openssl
CLI (уже используются HTTP тестами); Python h2 для WebSocket не нужен.

Официальная документация и исходники, использованные при реализации:

- [Boost.Beast 1.90.0: websocket::stream](https://www.boost.org/doc/libs/1_90_0/libs/beast/doc/html/beast/ref/boost__beast__websocket__stream.html)
- [Boost.Beast: Timeouts](https://www.boost.org/doc/libs/latest/libs/beast/doc/html/beast/using_websocket/timeouts.html)
- [Boost.Beast 1.90.0: stream.hpp](https://github.com/boostorg/beast/blob/boost-1.90.0/include/boost/beast/websocket/stream.hpp)
- [Boost.Beast 1.90.0: handshake implementation](https://github.com/boostorg/beast/blob/boost-1.90.0/include/boost/beast/websocket/impl/handshake.hpp)
- [Boost.Beast 1.90.0: HTTP parser limits](https://github.com/boostorg/beast/blob/boost-1.90.0/include/boost/beast/http/basic_parser.hpp)
- [Boost.Beast 1.90.0: timeout options](https://github.com/boostorg/beast/blob/boost-1.90.0/include/boost/beast/websocket/stream_base.hpp)
- [RFC 6455](https://www.rfc-editor.org/rfc/rfc6455), [RFC 3629](https://www.rfc-editor.org/rfc/rfc3629)
- [Сетевое ядро QXSLib](net.md).

## Unix WebSocket и mTLS client (0.2.0)

`Options.local = net::UnixEndpoint{path, server_uid, optional_gid}`:
URL только `ws://localhost/...`. Внутренний transport на Asio local socket
проходит через тот же State, очередь, deadline, reconnect и generation;
DNS/TCP/TLS не вызываются. До WebSocket upgrade проверяются kernel peer
credentials; несовпадение UID/GID терминально, не reconnect. Plaintext
TCP по-прежнему не принимает прикладные headers; Unix допускает их после
проверки peer. Binary messages сохраняются без преобразования.

`Options.tls.identity = net::TlsIdentity{origin, chain_file, key_file}`
для точного WSS origin. mTLS использует immutable TLS context, не
отправляет client certificate другому origin. Ротация — новый Client и
повторное подключение приложения. См. [transport-v2.md](transport-v2.md).
