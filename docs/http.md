# HTTP Client (QXS::http)

Асинхронный HTTP/HTTPS transport для приложений QXSLib. Не является
REST SDK, HTTP server, биржевым адаптером или самостоятельным сервисом.

## Сборка

Требуется Linux, C++23, CMake >= 3.28, Net, libcurl >= 8.10 с OpenSSL 3
backend и `CURL_VERSION_THREADSAFE`. Runtime проверяется при `create`.
Минимальная версия API не является обещанием полной проверки всех версий
libcurl. Целевое окружение — libcurl 8.18.0. HTTP/2 используется, только
если сборка curl сообщает `CURL_VERSION_HTTP2` и сервер согласует h2
через TLS/ALPN; иначе HTTP/1.1. HTTP/3 и cleartext h2c не включаются.

```cmake
set(QXSLIB_BUILD_TESTS OFF)
set(QXSLIB_BUILD_NET ON)
set(QXSLIB_BUILD_HTTP ON)
set(QXSLIB_BUILD_JSON OFF)
set(QXSLIB_BUILD_LOG OFF)
add_subdirectory(path/to/QXSLib)
target_link_libraries(application PRIVATE QXS::http)
```

HTTP не включает JSON/Config/Log. Net — PUBLIC dependency, поскольку
его типы входят в публичный контракт HTTP. CURL::libcurl — PRIVATE
реализация; для статической библиотеки CMake передаёт потребителю
link-only зависимость. В публичном заголовке нет CURL/CURLM.

## Пример владения и использования

```cpp
#include <qxs/http/client.hpp>
#include <chrono>
#include <future>
#include <iostream>

int main()
{
    using namespace std::chrono_literals;
    auto client = qxs::http::Client::create();
    if (!client) return 1;
    auto deadline = qxs::net::Deadline::after(10s);
    if (!deadline) return 2;

    std::promise<qxs::http::Outcome> promise;
    auto future = promise.get_future();
    auto submitted = (*client)->async_request(
        qxs::http::Request("https://example.com/", *deadline),
        [p = std::move(promise)](qxs::http::Outcome result) mutable
        {
            p.set_value(std::move(result));
        });
    if (!submitted) return 3;

    // Только поток приложения, НЕ Multi worker.
    auto result = future.get();
    if (!(*client)->shutdown()) return 4;
    if (!result)
    {
        std::cerr << result.error().code.message() << '\n';
        return 5;
    }
    std::cout << result->status << '\n';
    return 0;
}
```

Для production один Client обслуживает много операций. Не создавать
клиент на каждый запрос: это уничтожает пользу connection pooling.
Для разных TLS trust policies создаются отдельные клиенты. `example.com`
в примере — иллюстрация API, не зависимость тестов от внешней сети.

## Потоки и lifetime

- `Client::create` возвращает уникального владельца, не запускает
  сетевой запрос. Один `CURLM` на клиента, один Multi worker и один
  собственный DNS executor thread. Системный DNS/Asio может иметь свои
  внутренние worker threads; число запросов не равно числу потоков.
- Инициализация Multi до публикации Client; дальнейшие add/perform/poll/
  info_read/remove/cleanup выполняются исключительно владельцем.
  При частично неудавшейся инициализации RAII освобождает ресурсы.
- Каждый Job имеет стабильный адрес до `curl_multi_remove_handle`.
  Easy создаётся для каждой попытки заново; connection cache Multi
  сохраняется. `curl_slist` и body живут дольше Easy.
- Producers и `std::stop_callback` не вызывают Easy/Multi. Linux eventfd
  служит сигналом готовности для `curl_multi_poll`; нет sleep polling.
- Очередь и счётчики защищены одним mutex. `closed` публикуется release,
  callbacks читают acquire; relaxed чтение внутри того же mutex
  достаточно. DNS completion передаёт результат через отдельный mailbox
  с mutex, не обращаясь к полям Job. Stop callback не захватывает Job.
- После успешного admission handler вызывается ровно один раз, в Multi
  worker (в том числе при отмене/shutdown). При ошибке admission handler
  не вызывается. Handler может начаться до возвращения `async_request`
  в producer, поэтому его состояние нужно подготовить заранее.
- `std::move_only_function` позволяет владеть promise, unique_ptr и
  другими перемещаемыми объектами. Не захватывать ссылки на уже
  уничтоженные объекты. Callback должен быть быстрым, неблокирующим;
  тяжёлую обработку передавать собственному executor приложения.
- Callback может вызвать `async_request`, `statistics`, `request_stop`.
  Исключение из него перехватывается, счётчик `callback_exceptions`
  увеличивается. Не удерживаем внутренний mutex во время вызова handler.
  Destructors пользовательских captured объектов не должны бросать или
  реентерабельно обращаться к Client во время неудачного admission.
- Вызов `shutdown` из handler инициирует остановку, но возвращает
  `resource_deadlock_would_occur`. Уничтожение Client из его handler —
  нарушение контракта (terminate). Разрушение и producer calls не должны
  выполняться конкурентно без внешнего управления временем жизни.
- `request_stop` закрывает admission и сигнализирует worker; `shutdown`
  отменяет pending/active, дожидается callbacks, join Multi и DNS.
  Повторный shutdown допустим. Cached sockets закрываются при shutdown.
  Системный getaddrinfo не гарантирует физическую отмену: DNS thread
  может задержать join. Заблокированный handler также задерживает join.
- Неожиданный отказ `curl_multi_remove_handle` после успешного add —
  нарушение внутреннего инварианта. Продолжение с уничтожением Job при
  подключённом Easy небезопасно, поэтому fail-stop (`std::terminate`).
- Один process-lifetime `curl_global_init` через локальный static;
  cleanup при завершении процесса, не при уничтожении Client. Другие
  потребители curl отвечают за собственный init/cleanup. Не вызывать
  чужой cleanup и не выгружать модуль, пока есть активные клиенты.
  Создавать/уничтожать клиенты до завершения статической инициализации/
  деинициализации приложения; не запускать их из глобальных деструкторов.

## Admission и ресурсы

`async_request` принимает Request и handler по значению. До публикации
проверяются deadline, stop token, URL, policy, метод, заголовки и лимиты.
Ошибка `std::errc::no_buffer_space` означает отказ по admission;
приложение может позже принять решение о новой постановке. Успешный
admission не означает установления соединения, отправки или ответа.

| Options | Значение по умолчанию |
|---|---:|
| max_requests (pending + active) | 128 |
| max_active (DNS + transport) | 32 |
| max_dns (физически незавершённые DNS) | 64 |
| max_request_body | 2 МиБ |
| max_response_body | 4 МиБ |
| max_request_header_bytes | 32 КиБ |
| max_response_header_bytes | 64 КиБ |
| max_request_headers | 128 |
| max_response_lines | 256 |
| max_admitted_bytes | 128 МиБ |
| max_total_connections | 32 |
| max_host_connections | 8 |
| max_cached_connections | 32 |
| max_concurrent_streams | 32 |
| max_idle_seconds | 60 с |
| max_lifetime_seconds | 300 с |
| connect_timeout | 5 с |

`max_admitted_bytes` учитывает резерв под принятые payloads, response,
headers, URL/redirect history и ограниченные структуры. Это не строгий
RSS-limit: внутренние буферы curl/OpenSSL, системные сокеты, allocator,
capacity строк/векторов ответа и captured объекты handler могут требовать
дополнительной памяти. Ответ, уже переданный приложению, не входит в
admission. Для жёстких ограничений процесса использовать cgroup и
ограниченные очереди потребителей. Перезапись oversized buffer не нужна:
C callbacks прекращают передачу до добавления байтов сверх лимита.

`max_active` включает ожидание DNS и подключения. Если физически
незавершённые DNS исчерпали `max_dns`, Net возвращает no_buffer_space,
запрос завершается ошибкой. Не создаём неограниченную DNS wait queue.
Connection limits относятся к одному Multi; per-host semantics определяет
libcurl (с учётом CONNECT_TO destination). Multiplexed streams не равны
TCP connections. `max_cached_connections` — цель для connection cache,
не разрешение создать безграничное число активных соединений.

## HTTP request/response

- `Method`: GET, HEAD, POST, PUT, PATCH, DELETE, OPTIONS. Нет произвольной
  строки метода, TRACE/CONNECT/Upgrade. GET/HEAD body запрещено.
  POST/PUT/PATCH имеют явную длину, включая ноль. DELETE/OPTIONS могут
  иметь body, если он задан. NUL в body допустим. Точные исходные bytes
  сохраняются; JSON не парсится и не пересериализуется.
- `CURLOPT_REQUEST_TARGET` + `CURLOPT_PATH_AS_IS` сохраняют encoded
  target из Net::Url, порядок параметров и отсутствие автоматической
  нормализации path на первоначальном запросе. Redirect разрешает
  относительные URL как отдельную операцию URI resolution.
- Имя header — ASCII HTTP token. Запрещены NUL, CR, LF, controls,
  leading/trailing OWS и дубли имён без учёта регистра. Пустое значение
  передаётся как пустой header через форму `Name;` libcurl. Transport
  framing/Host/proxy/upgrade/Accept-Encoding/Expect контролирует клиент.
  Пользовательский Content-Type и Authorization допускаются при
  подходящем контракте (redirects отключены для любых user headers).
- Не утверждаем byte-for-byte равенство wire header order/casing между
  HTTP/1.1 и HTTP/2. h2 кодирует поля по HPACK, имена lower-case.
  Подписывать следует именно тот canonical request, который требует API.
- Response содержит final status, все информационные 1xx blocks
  последнего hop, поля и trailers, повторные headers не сливаются.
  Unsupported 101, malformed header, obs-fold, bare LF отклоняются.
  Статус 4xx/5xx — нормальный HTTP response (включая body/Retry-After).
- По умолчанию нет декомпрессии content encoding. Если `decompress=true`,
  curl объявляет свои поддерживаемые encodings, а лимит применяется к
  распакованным данным. Transfer framing (например, chunked) декодируется.
  При декомпрессии исходные Content-Encoding/Length headers не меняются;
  они могут не соответствовать длине возвращённого тела.
- При транспортной ошибке частичный response не возвращается как успех.
  Это bounded in-memory API, не streaming HTTP client. Лимиты на body
  и headers применяются отдельно к каждому redirect hop. Число hops
  ограничено; промежуточные тела не копируются в финальный response.

## Endpoint policy и DNS pinning

Доверенные origin создаются приложением из доверенной конфигурации, не
из пользовательских URL. Default `EndpointPolicy::public_only` требует
HTTPS, стандартный порт и публичные endpoints. Для локальных тестов
используется явный `trusted_origin` и allowlist конкретных IP.

Каждый hop проходит строгий Net::parse_url, check_url, асинхронный
DnsResolver/approve_endpoints. Проверяется весь DNS ответ. IP literal
не требует системного DNS. Системный DNS используется заново на каждый
hop/запрос, не назначается искусственный TTL. `CONNECT_TO` указывает
числовой выбранный IP и порт без изменения URL hostname. В отличие от
`RESOLVE`, нет конкурентной записи общего host->address override.

`OPENSOCKETFUNCTION` сверяет sockaddr перед созданием нового сокета.
`PREREQFUNCTION` сверяет IP/port непосредственно перед допуском HTTP,
в том числе при reuse и multiplexing. Несовпадение — peer_denied,
а не повод отправить на непроверенный адрес. При определённых ошибках
установления TCP до допуска к отправке разрешается следующий адрес из
того же проверенного списка. Все адреса используют один deadline.

При каждом запросе и каждом redirect политика проверяется заново даже
если cache содержит ранее разрешённое подключение. Не все разные
EndpointPolicy требуют физически разных caches: reuse возможен только
если конкретный peer разрешён текущим полным результатом DNS и совпадает
с выбранным endpoint; TLS trust scope один на Client. Для разных trust
policies или изоляции приложений — отдельный Client.

Proxy явно выключен (`CURLOPT_PROXY=""`, `NOPROXY="*"`), нет netrc,
cookie engine, auto-auth negotiation, auto-referer, Alt-Svc, HSTS,
автоматического redirect, SOCKS, CONNECT tunnel. Unix допускается только в отдельном local-only Client. HSTS
выключается, если доступен. Alt-Svc не активируется на свежих Easy;
в частности 8.10.1 отклоняет `CURLOPT_ALTSVC_CTRL=0` (не устанавливаем).

Защита не заменяет egress firewall, sandbox и доверенный DNS/OS.
IP-классификация не определяет реальную маршрутизацию, NAT или туннели.
На Linux системное окружение, CA paths и настройки OpenSSL должны быть
доверенными. Не использовать TLS_KEYLOG/SSLKEYLOGFILE в production.

## TLS

Обязательный OpenSSL 3 backend. Net::create_client_tls_context загружает
системные roots и/или явный CA file. Из контекста берётся собственная
reference-counted ссылка X509_STORE. Не используем общий SSL_CTX между
Asio и curl; SSL_CTX_FUNCTION устанавливает store в контекст curl,
TLS >= 1.2, SSL_VERIFY_PEER, запрет compression/renegotiation, строгие
OpenSSL flags NEVER_CHECK_SUBJECT и NO_PARTIAL_WILDCARDS. Ожидаемые SAN
берутся из текущего URL. libcurl сохраняет SNI и VERIFYHOST=2.

Перед отправкой, в том числе по reused connection, проверяется active
SSL через CURLINFO_TLS_SSL_PTR: успешный handshake, verify result, leaf,
версия TLS, DNS/IP SAN. Отсутствие TLS pointer или ошибка — fail closed.
TLS session ID cache и early data не включаются; при повторном
использовании уже установленного соединения новый handshake не нужен.
Разные trust stores не смешиваются. Если CA/системная политика изменилась,
пересоздать Client; текущая цепочка не проверяется заново как отдельный
новый handshake на каждом запросе. В частности reuse ограничен idle и
lifetime, но не обещает мгновенное обнаружение отзыва сертификата.

## Redirect и повтор операций

По умолчанию `disabled`: статус 3xx возвращается приложению. Режимы
`same_origin` и `policy_checked` разрешены только для GET/HEAD без
пользовательских headers и body. Поэтому клиент не переносит Authorization,
Cookie, API keys, подпись, body или условные headers на redirect. Не
использовать signed URLs для автоматических redirects; URL/Location
могут содержать секретные query, и библиотека не может определить их
смысл. Для API с подписями оставить redirects disabled.

Поддерживаются 301, 302, 303, 307, 308 в разрешённом профиле GET/HEAD.
Location должен быть единственным, непустым, без fragment/userinfo.
Absolute URI и network-path reference валидируются Net до разрешения;
relative path/query разрешаются CURLU, затем снова Net. Нет downgrade
HTTPS->HTTP, циклов, бесконечных переходов. Default max_redirects=5,
допустимая верхняя граница 16. Другие 3xx возвращаются приложению.

Автоматических прикладных retries нет. libcurl может внутренне попытаться
повторить запрос после сбоя reused connection/HTTP2 stream. В изученной
реализации curl 8.18 retry возвращается к state_do с вызовом PREREQ;
второй допуск блокируется `replay_denied`. При обновлении libcurl этот
контракт необходимо перепроверять. Это не гарантия exactly-once на
удалённом сервере. Fallback адреса до допуска не является повторной
отправкой HTTP request; если отправка могла произойти, не fallback.

`Failure::delivery`:

- `not_sent`: ни один hop не прошёл PREREQ. Это локальная граница,
  не доказательство отсутствия TCP/TLS трафика.
- `possibly_sent`: PREREQ уже допущен хотя бы один раз. Даже если
  удалённая сторона ничего не получила, доказательства этого нет.

На timeout/disconnect после допуска торговая операция имеет неизвестный
результат. Приложение сверяет её с официальным API, idempotency key,
client order ID и устойчивым журналом. Backoff и RateLimiter Net можно
использовать на прикладном уровне, они не включены автоматически.

## Deadline и cancellation

Deadline — абсолютный steady_clock из Net, максимум 24 часа на создание.
Один deadline охватывает admission, очередь, DNS, подключение, TLS,
redirect и чтение. В libcurl передаётся остаток в миллисекундах, ноль
никогда не превращается в «без ограничения». Connect timeout — минимум
настроенного лимита и remaining. При наблюдении stop и deadline вместе
приоритет у cancellation. Полностью завершённая операция не меняется
задним числом при последующем stop. Наблюдение дедлайна требует работы
worker: callback приложения или системная операция может задержать
доставку результата. `request_stop` не обещает физическую мгновенную
отмену DNS. Внешнее время suspend следует семантике Net::Deadline.

## Ошибки, диагностика и статистика

Admission — `qxs::Result<void>`. Completion — `http::Outcome`, то есть
`std::expected<Response, Failure>`. HTTP status не смешивается с
транспортом. Ошибки Net и std::errc сохраняются; нарушения HTTP относятся
к qxs.http; ошибки C API имеют категории qxs.curl.easy/qxs.curl.multi.
При наличии исходный CURLcode/CURLMcode и OS errno сохраняются отдельно.
Не обещаем, что любой errno относится к точной причине ошибки (это
диагностика curl, а не новый системный вызов).

`elapsed` измеряется от создания принятого Job до результата (не включает
работу пользовательского callback); `resolver_elapsed` суммирует
интервалы DNS до обработки mailbox, включая планирование executor.
`TransferMetrics` — значения getinfo последней easy попытки, а не всего
запроса с redirect/fallback. Connect/TLS/first_byte/total — времена от
начала transfer, не независимые длительности стадий. При reuse connect
и tls отсутствуют, tls=0 не выдаётся за измеренный handshake. Bytes —
счётчики curl, не размер HTTP wire frame и не размер decompressed buffer.
`http_version` — числовое значение CURL_HTTP_VERSION_*. `new_connections`
не измеряет число всех сокетов процесса. `nullopt` — значение недоступно.

Snapshot `statistics()` потокобезопасен. Инварианты:

- accepted = completed + pending + active;
- completed = succeeded + failed + canceled + timed_out;
- rejected не входит в accepted; limit_failed/transport_failed —
  дополнительные подмножества диагностических ошибок;
- callback_exceptions не меняет исход транспортной операции.

Библиотека не журналирует запросы, URL, body, API keys и response headers.
Не использует CURL verbose/errorbuffer как публичное сообщение. Код
ошибки — безопасная диагностическая основа, а данные запроса/ответа
могут быть секретными. Не выводить их в логи автоматически.

## Локальные тесты и границы проверки

`tests/unit/http_fixture.py` создаёт loopback HTTP/1.1/TLS серверы,
временный CA и certificates (openssl CLI), HTTP/2 через Python h2.
Никаких API keys, внешнего трафика или торговых операций. Python3 и
openssl CLI требуются только при сборке HTTP tests. Для h2 нужен
`python3-h2`, иначе CTest сообщает skipped (77); аналогично при отсутствии
HTTP/2 в runtime curl. Тесты не используют assert, выключаемый NDEBUG.

Проверяются методы и бинарное/пустое тело, exact target/header values,
4xx/5xx, 1xx, duplicate response fields, trailers, framing errors,
response/header/decompression limits, admission count/byte limits,
redirect deny/loop/limit, policy и header rejection, proxy environment,
TCP/TLS reuse, H2 два streams одного TCP, SAN/IP/SNI/trust scope,
отказ без HTTP data на запрещённом endpoint, ambiguous POST delivery,
отмена до admission, в pending и после server-side barrier, pending deadline,
параллельные producers, reentrant callback, callback exceptions, drain.

DNS fixture (`http_dns_fixture.cpp/.hpp`) перехватывает getaddrinfo
только для выделенного имени внутри Linux test executable; это
детерминированная подмена DNS-ответов, а не тест реального внешнего
DNS-сервера. TCP listeners на 127.0.0.1 и 127.0.0.2 реальны. Тест
проверяет смену ответа при живом connection cache, смешанный ответ,
конкурирующие политики одного origin и cancel/deadline до физического
завершения заблокированного lookup. Production transport не содержит
этой подмены. Fault injection OOM и исчерпывающий набор гонок не
покрыты. Имеющиеся тесты не доказывают отсутствие всех гонок,
уязвимостей или утечек.

## Официальные источники

- https://curl.se/libcurl/c/libcurl-multi.html
- https://curl.se/libcurl/c/curl_multi_poll.html
- https://curl.se/libcurl/c/curl_multi_info_read.html
- https://curl.se/libcurl/c/curl_multi_remove_handle.html
- https://curl.se/libcurl/c/CURLOPT_CONNECT_TO.html
- https://curl.se/libcurl/c/CURLOPT_OPENSOCKETFUNCTION.html
- https://curl.se/libcurl/c/CURLOPT_PREREQFUNCTION.html
- https://curl.se/libcurl/c/CURLOPT_SSL_CTX_FUNCTION.html
- https://curl.se/libcurl/c/CURLINFO_TLS_SSL_PTR.html
- https://curl.se/libcurl/c/CURLOPT_REQUEST_TARGET.html
- https://curl.se/libcurl/c/CURLOPT_HTTPHEADER.html
- https://curl.se/libcurl/c/CURLOPT_HEADERFUNCTION.html
- https://curl.se/libcurl/c/CURLOPT_WRITEFUNCTION.html
- https://curl.se/libcurl/c/CURLOPT_POSTFIELDS.html
- https://curl.se/libcurl/c/curl_url_set.html
- https://curl.se/libcurl/c/CURLMOPT_MAX_TOTAL_CONNECTIONS.html
- https://curl.se/libcurl/c/CURLMOPT_MAX_HOST_CONNECTIONS.html
- https://github.com/curl/curl/blob/curl-8_18_0/lib/multi.c
- https://github.com/curl/curl/blob/curl-8_18_0/lib/vtls/openssl.c
- https://docs.openssl.org/3.5/man3/X509_VERIFY_PARAM_set_flags/
- https://docs.openssl.org/3.5/man3/X509_check_host/

Проверять официальную документацию и конкретный исходный код при
обновлении libcurl/OpenSSL. Не экстраполировать результаты локальных
тестов на все платформы и версии зависимостей.

## Unix HTTP и клиентский mTLS (0.2.0)

```cpp
qxs::http::Options options;
options.local = qxs::net::UnixEndpoint{"/run/my-service/service.sock", 1000, std::nullopt};
// Request URL: http://localhost/v1/health; обычные deadline/callback.
// Не нужен EndpointPolicy для IP: сетевой маршрут отсутствует.
```

Local profile: один неизменяемый pathname и ожидаемый server UID/GID;
без DNS, TCP, proxy, TLS, redirects и TCP fallback. URL только
http://localhost/ с default port. libcurl OPENSOCKET допускает лишь
AF_UNIX и точный pathname; PREREQ проверяет SO_PEERCRED на полученном
сокете перед первым байтом HTTP. FRESH_CONNECT + FORBID_REUSE для local:
OPENSOCKET не вызывается при reuse, поэтому дескриптор нельзя переносить
между Easy. TCP/TLS pool не изменяется. Доставка/cancellation такие же.

Для mTLS задайте `options.tls.identity = net::TlsIdentity{origin,
certificate_chain_file, private_key_file}`. Origin — точный HTTPS origin
с `/`; trust roots обязательны. Identity загружается один раз, private key
из безопасного файла QXSLib, без интерактивного пароля. Другой origin и
любой redirect запрещены. Curl получает отдельный SSL_CTX с тем же trust
store и копией заранее загруженной identity. Один Client — одна identity;
при ротации создать новый Client. Не передавать ключ в request headers.

См. [docs/net.md](net.md), [docs/transport-v2.md](transport-v2.md).
