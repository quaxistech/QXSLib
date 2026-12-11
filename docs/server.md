# QXSLib — асинхронный Server

## 1. Назначение и границы

`QXS::server` предоставляет инфраструктуру сервисных HTTP API и двунаправленных
WebSocket streams. Не является самостоятельным daemon, reverse proxy, web
framework или реализацией QXSGateway. Не включает маршруты бирж, JSON-протоколы,
авторизацию пользователей, базы данных и торговые команды.

Один `Server` — один listener:

- TCP + HTTP/1.1 + WebSocket (`ws`);
- TCP + TLS + HTTP/1.1 + WebSocket (`https`/`wss`);
- Linux Unix domain stream socket + HTTP/1.1 + WebSocket.

TCP/TLS и Unix являются транспортами одного API. Отдельный raw TCP/TLS
протокол, произвольный binary RPC, HTTP/2, HTTP/3, CONNECT, proxying, static
files и streaming uploads здесь не реализуются. Это ограниченный in-memory
профиль для управляемых сервисных клиентов, а не все возможности HTTP.

## 2. Зависимости и сборка

```cmake
set(QXSLIB_BUILD_TESTS OFF)
set(QXSLIB_BUILD_NET ON)
set(QXSLIB_BUILD_SERVER ON)
add_subdirectory(path/to/QXSLib)
target_link_libraries(application PRIVATE QXS::server)
```

`QXS::server` — статическая библиотека C++23, использует `QXS::net` как
существующий публичный источник Boost/OpenSSL/Threads/Core. Beast header-only.
Не требуется `QXS::http`, `QXS::websocket`, CURL, JSON, Config, Log или Python
при выключенных тестах. Unix security реализуется на Linux POSIX APIs.

## 3. Владение и модель выполнения

```text
Приложение / io_context (1..N рабочих потоков)
  ├─ Server A -> strand A -> State A -> TCP listener
  │                             ├─ Session 1
  │                             └─ Session 2
  └─ Server B -> strand B -> State B -> Unix listener
                                └─ Session 3
```

`Server::listen(executor, options, handlers)` синхронно валидирует options,
загружает доверенные TLS-файлы, выполняет локальный bind/listen и ставит первую
accept операцию в executor. Результат `std::expected<unique_ptr<Server>,error_code>`
означает, что listener создан. `port()` возвращает фактический порт (0 для Unix).
Если executor уже работает, callbacks могут начаться конкурентно с возвратом
`listen`; captures приложения должны быть полностью готовы заранее.

Asio executor принадлежит приложению. Никаких скрытых worker threads в Server.
Один strand сериализует состояние всех sessions данного listener. Разные
listeners на одном io_context могут выполнять handlers параллельно. Это
сознательное решение: меньше синхронизации, простые инварианты admission и
lifetime. Для масштабирования применяются несколько listeners/executors или
собственный bounded worker pool приложения. SO_REUSEPORT не используется.

`SessionImpl<Stream>` — шаблон с одной общей реализацией. Три instantiations
разнесены по `plain.cpp`, `tls.cpp`, `local.cpp`: иначе одна единица трансляции
Beast/SSL/coroutines потребляла бы слишком много памяти компилятора. У всех
transport I/O один и тот же state machine.

`boost::asio::awaitable`/`co_spawn` запускает coroutine на strand. `co_await`
приостанавливает coroutine, не блокируя рабочий поток. Parser, serializer и
payload остаются в coroutine frame до completion. Нельзя использовать
coroutine lambda с короткоживущими captures и предполагать, что captures
переживут suspend; здесь member coroutine удерживается через shared_ptr в
completion handler. Сетевые objects никогда не вызываются из producer thread.

`State` владеет acceptors, options, TLS context, callbacks. Его session map
содержит weak_ptr, а Session содержит shared_ptr<State>. Владеющие references
принадлежат active operations, timers и mailbox wake; циклического владения
State<->Session нет. `Reply`/`WebSocket` — weak handles, не продлевающие жизнь
сокета между вызовами. Для конкретного метода weak_ptr::lock временно удерживает
Session. Global active slot освобождается только после destruction Session,
а не в момент close socket (старые I/O ещё могут хранить буферы).

Все пользовательские callbacks Server, включая send completion, выполняются
последовательно на strand. Они обязаны быстро вернуть управление; не ждать
другого callback того же strand, не делать блокирующий DNS, файловый/DB I/O,
сетевые запросы или sleep в обработчике. Состояние приложения вне strand — под
своей синхронизацией. Библиотека не может вытеснить зависший пользовательский
callback, поэтому все deadline/shutdown guarantees предполагают живой executor
и быстро завершающиеся callbacks. Не уничтожать execution_context, пока
операции ещё выполняются, и не использовать `io_context.stop()` вместо drain.

## 4. Публичный контракт

### HTTP

- `Handlers::http(Request, Reply)` получает владеющий Request, может переместить
  его в внешний worker queue и вернуть управление. Размер/время жизни этих
  объектов после передачи приложению учитывает уже само приложение.
- `Request.peer` — действительный socket peer; не доверяем X-Forwarded-For.
  `method`, encoded `target`, headers, binary body. `find_header(name)` ищет
  поле без ASCII-регистра и возвращает optional<string_view> на данные Request;
  не хранить этот view после уничтожения или изменения Request.
- `Reply::respond(Response)` потокобезопасен. Успех — однократное admission
  ответа, не подтверждение записи HTTP/TCP. Неуспех не потребляет право
  ответить, если причина — invalid_response или allocation failure. Невалидный,
  просроченный, повторный или относящийся к старому request epoch ответ не
  попадает в другой запрос. `Reply` не имеет отдельного completion callback:
  ошибки сетевой записи идут в `Handlers::error`, общие счётчики — Statistics.
- Отсутствие handler -> 404, exception handler -> 500, отсутствие допустимого
  ответа до application_timeout -> 504 с Connection: close. Не отражаем
  exception.what(), недоверенные header/body в автоматически созданном ответе.
- Один незавершённый запрос на connection. Keep-alive и уже полученные байты
  следующих запросов сохраняются. Ответы идут строго последовательно. При
  достижении max_requests_per_connection соединение закрывается.
- Поддерживаются обычные методы, включая GET/HEAD/POST/PUT/PATCH/DELETE/OPTIONS
  с origin-form. CONNECT/TRACE отклоняются. Точное решение route/method
  authorization принимает приложение, а не библиотека.

Пример (упрощённый локальный endpoint, не публичный API):

```cpp
#include <qxs/server/server.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/signal_set.hpp>
#include <csignal>
#include <iostream>

int main()
{
    namespace srv = qxs::server;
    boost::asio::io_context io;
    srv::Options options;
    options.address = "127.0.0.1";
    options.port = 8080;
    options.allowed_hosts = {"localhost:8080", "127.0.0.1:8080"};
    srv::Handlers handlers;
    handlers.http = [](srv::Request request, srv::Reply reply)
    {
        srv::Response response;
        if (request.method == "GET" && request.target == "/health")
        {
            response.headers.push_back({"Content-Type", "text/plain"});
            response.body = "ok";
        }
        else response.status = 404;
        // В реальном приложении обработайте ошибку admission.
        if (auto result = reply.respond(std::move(response)); !result)
            std::cerr << result.error().message() << '\n';
    };
    auto result = srv::Server::listen(io.get_executor(), std::move(options), std::move(handlers));
    if (!result)
    {
        std::cerr << result.error().message() << '\n';
        return 1;
    }
    auto server = std::move(*result);
    // Asio signal handler выполняется на executor, а не внутри POSIX
    // async-signal context. Не вызываем Server из raw signal handler.
    boost::asio::signal_set signals(io, SIGINT, SIGTERM);
    signals.async_wait([&](boost::system::error_code error, int)
    {
        if (!error)
        {
            auto stopped = server->request_stop();
            if (!stopped) std::cerr << stopped.error().message() << '\n';
        }
    });
    io.run();
    return server->statistics().stopped ? 0 : 1;
}
```

Свой worker pool: handler ставит move-owned Request и Reply в ограниченную
очередь, worker вычисляет ответ и вызывает `reply.respond(...)`. На стадии
admission worker должен обработать переполнение своей очереди, например 503.
Если client исчез, поздний Reply может быть отклонён. До application deadline
socket не читается параллельно с ожиданием Reply, поэтому remote disconnect
может обнаружиться только при записи ответа либо после тайм-аута. Не считать
наличие Reply доказательством того, что клиент жив.

### HTTP framing и строгий профиль

Beast разбирает HTTP/1.1 с явными `header_limit` и `body_limit`. Заголовок и
тело используют один абсолютный read deadline; Slowloris не получает новый
дедлайн на каждый байт или начало body. `http_buffer` ограничен header limit +
8192 bytes и сохраняет read-ahead. Приложение видит уже нормализованные Beast
headers, а не исходные сырые header octets. Точный target не нормализуется.

Обязателен один Host; `allowed_hosts` (если задан) сравнивается по ASCII без
регистра, порт должен совпасть как часть строки. Это не DNS lookup и не
авторизация. Отсутствие allowlist не запрещает неизвестные, синтаксически
корректные Host. Для публичного сервиса и localhost/browser API задавать
явный allowlist и прикладную авторизацию.

В профиле разрешён один числовой Content-Length или отсутствие body; все
повторные request fields, comma-list Content-Length, Transfer-Encoding,
Trailer, Expect и Content-Encoding кроме identity отклоняются до handler.
Абсолютные URI, authority form, `//`, fragment, raw backslash и malformed
percent-escape не принимаются. Encoded path/query передаётся приложению как
есть: безопасность декодирования, нормализация и route ACL — ответственность
приложения; не превращать target напрямую в filesystem pathname. Профиль
отклоняет валидные для более общего HTTP chunked/Expect/HTTP1.0 запросы
осознанно; не выдавать его за полный универсальный HTTP receiver или proxy.

| HTTP status | Причина |
|---|---|
| 400 | Неподдерживаемое/неоднозначное framing, malformed request/upgrade |
| 405 | CONNECT/TRACE |
| 413 | Body limit |
| 415 | Content-Encoding |
| 417 | Expect |
| 421 | Host не в настроенном allowlist |
| 431 | Header limit / fields limit |
| 505 | HTTP version |
| 500 | Исключение прикладного handler |
| 504 | Application deadline |

Ошибки при чтении header/body по возможности возвращаются как HTTP status и
закрывают соединение. При timeout/reset сокет закрывается, не обещаем, что peer
получит error response. При раннем отказе непрочитанные байты не дренируются
бесконечно, Linux может вернуть RST; это не подтверждение доставки ответа.

`Response.status` 200..599. 1xx формирует только Beast upgrade, а не handler.
Content-Length, Transfer-Encoding, Connection, Upgrade, Trailer и другие
служебные поля запрещено задавать приложению. Библиотека формирует framing.
Имена — HTTP token, значения — printable ASCII, CR/LF/NUL/HTAB/obs-text
запрещены в проверяемых значениях. Повторные response fields (например
Set-Cookie) сохраняются отдельными. Тело `std::string` владеет бинарными
данными с NUL, без автоматической декомпрессии. HEAD передаёт только header
с длиной representation; 204/304 без тела и Content-Length, 205 с CL=0.

### WebSocket

`Handlers::upgrade(const Request&) -> UpgradeDecision` решает, разрешён ли
upgrade, по умолчанию false/403. Решение принимается на strand быстро,
до 101 и без доступа к незавершённому socket. Приложение должно проверять
маршрут, credentials, Origin, Host, mTLS identity/Unix UID и ограничения роли.
Нельзя автоматически разрешать upgrade на любом URL. Origin — защита browser
контекста, а не доказательство личности. Выбранный subprotocol проверяется
на точное присутствие в client offer и RFC token grammar. Beast выполняет
protocol upgrade validation и accept key. HTTP Upgrade с body или уже
прочитанными post-header bytes отклоняется; пакет TCP может быть разбит,
поэтому это не обещание обнаружить все frames, которые клиент отправил рано.
Клиент обязан дождаться 101. Per-message deflate отключён, расширения не
согласовываются; отсутствует автоматическая декомпрессия.

`Handlers::opened(WebSocket, const Request&)` после успешного 101; request
reference действительна только во время callback. `Handlers::message` получает
полный owning text/binary message, не отдельные fragments. Beast валидирует
маску, RSV, UTF-8 входящего text, обрабатывает continuation и control frames.
`max_message_bytes` применяется к целому incoming message. Приложение может
ответить через handle или сохранить его для server push в любом потоке.

```cpp
handlers.upgrade = [](const qxs::server::Request& r)
{
    // Условный пример: реальный token не хранить в исходниках.
    // Здесь только демонстрация route/subprotocol; добавьте авторизацию
    // приложения прежде, чем включать этот route в публичный listener.
    return qxs::server::UpgradeDecision{r.peer.local && r.target == "/events", "qx.v1", 403};
};
handlers.message = [](qxs::server::WebSocket ws, qxs::server::Message message)
{
    auto accepted = ws.send(std::move(message), [](qxs::server::SendResult result)
    {
        // written означает локальную запись, не прикладное подтверждение.
        if (result.error) std::cerr << result.error.message() << '\n';
    });
    if (!accepted) std::cerr << accepted.error().message() << '\n';
};
```

`WebSocket::send(Message, SendHandler)` проверяет вид сообщения, длину и
исходящий UTF-8 (RFC 3629). Handler обязателен и допускает move-only capture.
Одно активное `async_write`; mailbox mutex удерживается только при постановке,
извлечении или освобождении слота. Post wake coalesced: producer не создаёт
unbounded очередь tasks. Лимиты количества и payload bytes включают active
write. FIFO по порядку захвата mailbox lock, не по wall-clock порядку нескольких
producer threads. Слот возвращается до вызова completion; handler может
реентерабельно send/close/stop. Исключения send handler диагностируются, но
не выходят из Asio event loop.

| Delivery | Контракт |
|---|---|
| not_sent | Запись не инициирована, например очередь отменена/просрочена |
| possibly_sent | Запись инициирована/могла быть инициирована, ошибка/abort/timeout |
| written | Локальный async_write завершился успешно |

Успех admission -> один completion на strand при нормальной эксплуатации
executor. Ошибка admission -> completion не вызывается. Deadline записи
начинается при admission и включает ожидание FIFO. Просроченная queued entry
не отправляется; timeout активного write повреждает framing, поэтому текущая
session закрывается. Не повторяем автоматически команды. `written` не
означает, что удалённая программа обработала message. Для delivery guarantees
использовать sequence/ACK/idempotency прикладного уровня.

Protocol heartbeat: `websocket::stream_base::timeout` + keep_alive_pings,
одна постоянная async_read coroutine. Beast отправляет автоматический ping
и реагирует на отсутствие входящей активности. Это idle watchdog, а не
гарантированный фиксированный ping period. Текстовый/JSON heartbeat —
ответственность прикладного адаптера.

`WebSocket::close()` потокобезопасно прекращает admission, текущая write
может закончиться в своём deadline, ожидающая очередь получает not_sent;
затем async_close normal (1000), ограниченный close_timeout. Если клиент
прислал close, Beast завершает протокол и закрывает transport. Closed callback
для каждой успешно открытой WS session вызывается один раз после send
completions; `Failure.websocket_close_code` — полученный peer close code или 0
(не передаём недоверенный reason text). Read callback и async_close не
инициируют новую application write после начала close. Нет автоматического
reconnect на стороне сервера: новое соединение — новый id.

## 5. TLS/mTLS

`Options::tls = TlsOptions{certificate_chain_file, private_key_file, client_ca_file}`.
Цепочка сертификата и ключ загружаются до listen из доверенных путей.
`SSL_CTX_check_private_key` проверяет соответствие. Интерактивный ввод
passphrase запрещён; профиль использует PEM key, доступный без prompt.
Обеспечить права на ключ и доверенный каталог самостоятельно (Secrets/оператор).
Не передавать пути TLS из сети. Содержимое ключа/сертификата не логируется.

- OpenSSL >= 3.0; minimum TLS1.2, TLS1.3 при поддержке; системная политика
  шифров OpenSSL сохраняется. No compression, no renegotiation, early data=0.
- Отключены session cache и tickets, чтобы новый handshake выполнял полный
  authentication path. Это компромисс CPU/простота security policy.
- ALPN HTTP/2 не согласовывается; SNI virtual hosting не реализован: один
  certificate chain на listener. Клиент должен проверять SAN и CA сервера.
- Непустой client_ca_file включает обязательную проверку client cert
  (verify_peer | verify_fail_if_no_peer_cert), проверку цепочки и SHA-256
  leaf certificate fingerprint. Только проверенная identity попадает в Peer.
  Приложение авторизует fingerprint/роль отдельно; mTLS не означает доступ
  ко всем endpoint. Не реализованы CRL/OCSP policy и hot reload сертификата;
  ротация — новый listener/context с доверенной конфигурацией.
- HTTP normal close выполняет bounded SSL async_shutdown, WS использует
  официальный SSL teardown Beast. TLS truncation диагностируется, socket
  закрывается; не выдаётся гарантия получения данных клиентом.

Plain TCP разрешён только на loopback по умолчанию. Явное включение
allow_non_loopback_plaintext снимает этот запрет, но не обеспечивает
confidentiality/authentication. Не передавать credentials по нему. IPv6
listener устанавливает v6_only; IPv4/IPv6 — отдельные listeners. Нет DNS bind,
proxy protocol, X-Forwarded-For trust и SO_REUSEPORT.

## 6. Unix domain socket

```cpp
qxs::server::Options options;
options.unix_path = "/run/my-service/service.sock";
// По умолчанию: owner=euid, directory 0700, socket 0600, same UID.
// Для межпользовательского профиля оператор создаёт directory 0750/0710,
// owner=service UID, group=selected GID (не group-writable).
options.unix_group = 1001;
options.unix_allowed_uids = {1000, 1002}; // явный список Linux UID
```

Только абсолютный Linux pathname socket, без symlinks в компонентах,
`.`/`..`, NUL, abstract namespace. TLS/port не используются. Directory
принадлежит effective UID; в group profile GID обязан совпадать, права
0750/0710, socket 0660. Default — 0700/0600. Directory не writable для
клиентов. POSIX supplementary groups проверяются ядром при connect;
SO_PEERCRED возвращает UID, effective GID, PID. Сервер дополнительно
проверяет UID по allowlist. В default profile — только service UID.
Никогда не авторизовать по PID одному, HTTP headers или заявленному client_id.

Каталог открывается по компонентам через openat(O_NOFOLLOW), bind через
/proc/self/fd удерживает inode. Group и mode устанавливаются до listen.
Process-wide umask не меняется. Каждый listener удерживает flock на
соседнем файле `.lock` (0600, owner=euid, одна hard link). Занятый
flock означает занятое имя listener и возвращает `std::errc::file_exists`.
Другие системные ошибки flock сохраняются. Default — не удалять existing
pathname. При явном `unix_recover_stale=true` удаление
допустимо только при ранее существовавшем lock, эксклюзивном flock,
совпадающих owner/mode, kernel ECONNREFUSED и повторной проверке inode.
Не трогаем чужие файлы, symlinks, active sockets; внешний процесс того же
UID обязан соблюдать trust boundary. Lock-файл не удаляется. При остановке сравниваем device/inode,
удаляем только созданный socket. Ancestors и same-UID/root доверенные;
от них изоляция не гарантируется. Если inode не удалось установить,
неизвестное имя не удаляется. Прикладной ACL остаётся обязанностью сервиса.

Клиенты QXS::http и QXS::websocket используют `net::UnixEndpoint`,
проверяющий SO_PEERCRED сервера до отправки HTTP/upgrade.

## 7. Ресурсные ограничения и timeouts

| Параметр | Default |
|---|---:|
| max_connections | 64 |
| max_connections_per_ip (TCP) | 16 |
| backlog | 128 |
| max_header_bytes / max_header_fields | 16 KiB / 128 |
| max_request_bytes / max_response_bytes | 1 MiB / 1 MiB |
| max_requests_per_connection | 100 |
| max_message_bytes | 1 MiB |
| max_queue_messages / max_queue_bytes | 128 / 2 MiB |
| max_buffer_budget | 640 MiB |
| handshake_timeout | 10 s |
| read_timeout | 15 s |
| application_timeout | 15 s |
| write_timeout | 10 s |
| idle_timeout | 30 s |
| close_timeout | 5 s |
| shutdown_timeout | 20 s |

Admission до выделения Session; active slot удерживается до уничтожения всех
I/O references. Per-IP сравнивает фактический address, а не header. На
исчерпании лимита socket закрывается; после rejection/accept failure действует
100ms retry timer, ограничивающий spin. Backlog ограничивает ожидающие accept
соединения в ОС (фактический backlog может быть урезан kernel). Отдельно
прикладные rate limits на запросы/сообщения, firewall и ограничения worker
queues остаются задачей приложения.

При listen проверяется консервативная формула логического payload budget:

```text
per_connection = 2*max_request_bytes + 2*max_response_bytes
               + 2*max_message_bytes + max_queue_bytes
               + 4*max_header_bytes + 8192
per_connection * max_connections <= max_buffer_budget
```

Слагаемые жёстко ограничены: max_connections<=1024, header<=64 KiB,
request/response/message<=32 MiB, queue<=64 MiB, queue_count<=4096.
Проверяемая арифметика uint64_t в этих пределах не переполняется.
Это **не** предел RSS: allocator capacity, coroutine frames, TLS/OS buffers,
handles/callback captures, application-owned data и очереди workers не
подсчитываются точно. Выбирать значения по доступной памяти и нагрузочным
замерам. На слабом VPS снижать max_connections и размеры до нужного профиля.

`steady_timer` использует monotonic clock. Epoch отменяет действие уже
поставленных timer completions. Стадия проверяет absolute deadline и при
возврате I/O, поскольку готовый I/O может опередить готовый timer handler.
Отмена stage timer использует современный `cancel()` без deprecated overload,
cleanup noexcept. TLS, HTTP read (header+body), app reply, HTTP write и close
имеют отдельные интервалы; нет одного общего HTTP lifetime deadline, зато
ограничены все фазы и количество запросов. WS send deadline учитывает очередь.
Idle ping/pong и close timeout Beast дополнительно работают на websocket layer.

## 8. Остановка, ошибки и наблюдаемость

`request_stop(StopMode::drain)` публикует stop и ставит управляющую операцию
на strand. Новые соединения/запросы/WS send не принимаются. Listener закрывается,
Unix pathname удаляется после закрытия acceptor, retry timer отменяется.
Незавершённые TLS/read/upgrade закрываются. Уже dispatch HTTP callback может
отдать один ответ, активная HTTP write завершается в deadline; затем close.
У открытых WS — прекращение admission, нормальный close после active write,
pending writes отменяются. Общий shutdown_timeout начинается на strand при
обработке stop, затем оставшиеся sessions abort. Если response header уже
отправлен до drain, он может иметь keep-alive, но следующий request не принят.

`StopMode::abort` закрывает socket немедленно на strand, отменяет принятые
операции, callbacks сохраняют Delivery semantics. Повторный stop идемпотентен;
abort может усилить drain. Destructor Server делает best-effort abort, но
не блокируется и не заменяет явный shutdown. При неустранимой allocation
failure запрос stop может вернуть ошибку; оператору нельзя считать stop
успешным только по вызову метода.

`statistics().stopped` означает обработанный stop, завершение accept/retry и
нулевое количество живых sessions. Продолжить обслуживание executor до
дренирования remaining handlers и завершить собственные work guards/threads.
При `io_context.stop()` или уничтожении executor до drain нормальный contract
completion не обеспечивается. Никакой автоматической остановки общего
io_context: он может обслуживать другие подсистемы. Не выполнять блокирующее
ожидание остановки на strand.

`Failure{stage, std::error_code, websocket_close_code}` сохраняет системную
категорию, Boost native error code, собственный `qxs.server` Errc или std::errc.
Timeout нормализован в std::errc::timed_out. `error` callback не вызывается
для штатного operation_canceled/normal close. Ошибки callback приложения
перехватываются; HTTP -> 500, WS opened/message -> закрытие, send completion
-> diagnostic. Callback `error` не должен выбрасывать; исключения из него
подавляются во избежание рекурсивной ошибки. Статистика — независимые atomics,
не транзакционный снимок. Счётчики accepted/rejected/active, HTTP requests/
responses, WS opens/messages, admitted/completed sends, errors/timeouts.
`http_requests` включает корректные HTTP requests, направленные в Upgrade;
`http_responses` учитывает обычные HTTP responses, не 101 от Beast.
`completed` означает, что вызов send completion начат; closed происходит
после возвращения этих handlers. На `stopped` accepted sends == completed
при корректном lifetime executor.

## 9. Тестирование

Python fixture запускает production listener и два рабочих Asio threads
в C++ executable. Управляющие команды stdin только для тестов; клиенты
подключаются по настоящим sockets. Release tests используют проверки с
явным кодом возврата, не `assert`, отключаемые NDEBUG.

| CTest | Покрытие |
|---|---|
| qxslib.server_plain | HTTP methods/HEAD/binary, encoded target, duplicate response fields, malformed framing, caps, slow read, async reply/epoch, keep-alive, invalid response, exceptions, WS auth/subprotocol, concurrent producers, fragmentation, ping/pong, queue, peer/local close, idle, invalid mask/UTF-8/size, drain |
| qxslib.server_tls | Реальные HTTPS/WSS, CA/SAN, wrong host/untrusted, TLS shutdown, drain |
| qxslib.server_mtls | Обязательный client cert, проверенная fingerprint, отсутствие client cert отклонено до HTTP |
| qxslib.server_unix | Mode 0700/0600, default same UID; qxslib.transport_v2 дополнительно проверяет 0750/0660, explicit UID allowlist, IPC client peer verification, mTLS |
| qxslib.server_pressure | Нечитающий peer, bounded write deadline, Delivery possibly_sent, abort active/queued, exactly one send completion |

Тесты не проверяют межпользовательский SO_PEERCRED через смену UID без root,
все TLS cipher/version combinations, реальный IPv6 listener в каждой среде,
OOM injection, public hostile load или reverse-proxy interoperability.
Для production deployment требуются целевые санитайзеры, load test с реальными
payload и конфигурацией, обновлённые версии зависимостей, ACL/rate limits,
TLS cert operations и observability в конкретном приложении.

## 10. Источники и проверенная семантика

- Boost.Beast 1.90.0: https://github.com/boostorg/beast/tree/boost-1.90.0
  (websocket stream, HTTP parser, async_accept, async_close, generic
  basic_stream_socket teardown, SSL teardown; сравнение с Boost 1.83).
- Beast HTTP parser/serializer operations:
  https://www.boost.org/libs/beast/doc/html/beast/using_http/parser_stream_operations.html
- Beast WebSocket timeouts:
  https://www.boost.org/libs/beast/doc/html/beast/using_websocket/timeouts.html
- Asio co_spawn:
  https://www.boost.org/doc/libs/1_90_0/doc/html/boost_asio/reference/co_spawn.html
- Asio timer cancel:
  https://www.boost.org/doc/libs/1_90_0/doc/html/boost_asio/reference/basic_waitable_timer/cancel.html
- OpenSSL TLS minimum/options/peer verification:
  https://docs.openssl.org/3.5/man3/SSL_CTX_set_min_proto_version/,
  https://docs.openssl.org/3.5/man3/SSL_CTX_set_options/,
  https://docs.openssl.org/3.5/man3/SSL_CTX_set_verify/
- OpenSSL tickets/early data:
  https://docs.openssl.org/3.5/man3/SSL_CTX_set_num_tickets/,
  https://docs.openssl.org/3.5/man3/SSL_read_early_data/
- Linux unix(7): https://man7.org/linux/man-pages/man7/unix.7.html
- HTTP semantics/framing: https://www.rfc-editor.org/rfc/rfc9110,
  https://www.rfc-editor.org/rfc/rfc9112
- WebSocket: https://www.rfc-editor.org/rfc/rfc6455
- UTF-8: https://www.rfc-editor.org/rfc/rfc3629
