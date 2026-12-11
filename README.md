# QXSLib

Универсальная модульная библиотека C++23 для проектов QUAXIS.

## Назначение

QXSLib предназначена для повторного использования программных компонентов,
сокращения дублирования кода и унификации технических решений.

Библиотека использует стандартные возможности C++23 и существующие
открытые библиотеки. Собственные реализации добавляются только там,
где они необходимы.

QXSLib не является самостоятельным сервисом.

## Принципы

- Минимальное количество обязательных зависимостей.
- Независимые компоненты CMake.
- Отсутствие бизнес-логики конкретных приложений.
- Безопасность и предсказуемая обработка ошибок.
- Автоматическое тестирование.
- Повторное использование проверенного кода.
- Закрепление версий зависимостей.
- Потокобезопасность согласно контрактам компонентов.
- Явное управление временем жизни ресурсов.
- Ограниченное потребление ресурсов.
- Отсутствие скрытого глобального состояния там, где это возможно.

## Окружение разработки

- Ubuntu 26.04 LTS.
- GCC.
- C++23.
- CMake.
- Ninja.
- VS Code.

Фундаментальное ядро использует стандартную библиотеку C++23
и системные интерфейсы Linux.

### Основное окружение разработки

| Компонент | Версия |
|---|---|
| GCC | 15.2.0 |
| CMake | 4.2.3 |
| Ninja | 1.13.2 |
| Boost | 1.90.0 |
| spdlog | 1.15.3 |
| fmt | 10.1.1 |
| OpenSSL | 3.5.5 |
| libcurl | 8.18.0 |

Указанные версии соответствуют основному окружению разработки
и не являются минимальными требованиями всех компонентов.

## Сборка и тестирование

### Debug

```bash
cmake --preset debug \
    -DQXSLIB_BUILD_JSON=ON \
    -DQXSLIB_BUILD_LOG=ON \
    -DQXSLIB_BUILD_NET=ON \
    -DQXSLIB_BUILD_HTTP=ON \
    -DQXSLIB_BUILD_WEBSOCKET=ON \
    -DQXSLIB_BUILD_SERVER=ON \
    -DQXSLIB_BUILD_POSTGRES=ON \
    -DQXSLIB_BUILD_SQLITE=ON \
    -DQXSLIB_BUILD_JOURNAL=ON \
    -DQXSLIB_BUILD_DECIMAL=ON \
    -DQXSLIB_BUILD_MONEY=ON \
    -DQXSLIB_BUILD_MATH=ON \
    -DQXSLIB_BUILD_CRYPTO=ON \
    -DQXSLIB_BUILD_ENCODING=ON \
    -DQXSLIB_BUILD_CONCURRENCY=ON \
    -DQXSLIB_BUILD_PROCESS=ON \
    -DQXSLIB_BUILD_METRICS=ON \
    -DQXSLIB_BUILD_HEALTH=ON \
    -DQXSLIB_BUILD_CLI=ON \
    -DQXSLIB_BUILD_RUNTIME=ON

cmake --build --preset debug

ctest --preset debug
```

### Release

```bash
cmake --preset release \
    -DQXSLIB_BUILD_JSON=ON \
    -DQXSLIB_BUILD_LOG=ON \
    -DQXSLIB_BUILD_NET=ON \
    -DQXSLIB_BUILD_HTTP=ON \
    -DQXSLIB_BUILD_WEBSOCKET=ON \
    -DQXSLIB_BUILD_SERVER=ON \
    -DQXSLIB_BUILD_POSTGRES=ON \
    -DQXSLIB_BUILD_SQLITE=ON \
    -DQXSLIB_BUILD_JOURNAL=ON \
    -DQXSLIB_BUILD_DECIMAL=ON \
    -DQXSLIB_BUILD_MONEY=ON \
    -DQXSLIB_BUILD_MATH=ON \
    -DQXSLIB_BUILD_CRYPTO=ON \
    -DQXSLIB_BUILD_ENCODING=ON \
    -DQXSLIB_BUILD_CONCURRENCY=ON \
    -DQXSLIB_BUILD_PROCESS=ON \
    -DQXSLIB_BUILD_METRICS=ON \
    -DQXSLIB_BUILD_HEALTH=ON \
    -DQXSLIB_BUILD_CLI=ON \
    -DQXSLIB_BUILD_RUNTIME=ON

cmake --build --preset release

ctest --preset release
```

### Сборка только фундаментального ядра

```bash
cmake -S . -B build/core-only \
    -G Ninja \
    -DCMAKE_BUILD_TYPE=Debug \
    -DQXSLIB_BUILD_TESTS=ON \
    -DQXSLIB_BUILD_JSON=OFF \
    -DQXSLIB_BUILD_LOG=OFF \
    -DQXSLIB_BUILD_NET=OFF \
    -DQXSLIB_BUILD_HTTP=OFF \
    -DQXSLIB_BUILD_WEBSOCKET=OFF \
    -DQXSLIB_BUILD_SERVER=OFF \
    -DQXSLIB_BUILD_POSTGRES=OFF \
    -DQXSLIB_BUILD_SQLITE=OFF \
    -DQXSLIB_BUILD_JOURNAL=OFF \
    -DQXSLIB_BUILD_DECIMAL=OFF \
    -DQXSLIB_BUILD_MONEY=OFF \
    -DQXSLIB_BUILD_MATH=OFF \
    -DQXSLIB_BUILD_CRYPTO=OFF \
    -DQXSLIB_BUILD_ENCODING=OFF \
    -DQXSLIB_BUILD_CONCURRENCY=OFF \
    -DQXSLIB_BUILD_PROCESS=OFF \
    -DQXSLIB_BUILD_METRICS=OFF \
    -DQXSLIB_BUILD_HEALTH=OFF \
    -DQXSLIB_BUILD_CLI=OFF \
    -DQXSLIB_BUILD_RUNTIME=OFF

cmake --build build/core-only

ctest --test-dir build/core-only --output-on-failure
```

### Сборка только Core, Net и HTTP

```bash
cmake -S . -B build/http-only \
    -G Ninja \
    -DCMAKE_BUILD_TYPE=Debug \
    -DQXSLIB_BUILD_TESTS=ON \
    -DQXSLIB_BUILD_JSON=OFF \
    -DQXSLIB_BUILD_LOG=OFF \
    -DQXSLIB_BUILD_NET=ON \
    -DQXSLIB_BUILD_HTTP=ON \
    -DQXSLIB_BUILD_WEBSOCKET=OFF \
    -DQXSLIB_BUILD_SERVER=OFF \
    -DQXSLIB_BUILD_POSTGRES=OFF \
    -DQXSLIB_BUILD_SQLITE=OFF \
    -DQXSLIB_BUILD_JOURNAL=OFF \
    -DQXSLIB_BUILD_DECIMAL=OFF \
    -DQXSLIB_BUILD_MONEY=OFF \
    -DQXSLIB_BUILD_MATH=OFF \
    -DQXSLIB_BUILD_CRYPTO=OFF \
    -DQXSLIB_BUILD_ENCODING=OFF \
    -DQXSLIB_BUILD_CONCURRENCY=OFF \
    -DQXSLIB_BUILD_PROCESS=OFF \
    -DQXSLIB_BUILD_METRICS=OFF \
    -DQXSLIB_BUILD_HEALTH=OFF \
    -DQXSLIB_BUILD_CLI=OFF \
    -DQXSLIB_BUILD_RUNTIME=OFF

cmake --build build/http-only

ctest --test-dir build/http-only --output-on-failure
```

### Сборка только Core, Net и WebSocket

```bash
cmake -S . -B build/websocket-only \
    -G Ninja \
    -DCMAKE_BUILD_TYPE=Debug \
    -DQXSLIB_BUILD_TESTS=ON \
    -DQXSLIB_BUILD_JSON=OFF \
    -DQXSLIB_BUILD_LOG=OFF \
    -DQXSLIB_BUILD_NET=ON \
    -DQXSLIB_BUILD_HTTP=OFF \
    -DQXSLIB_BUILD_WEBSOCKET=ON \
    -DQXSLIB_BUILD_SERVER=OFF \
    -DQXSLIB_BUILD_POSTGRES=OFF \
    -DQXSLIB_BUILD_SQLITE=OFF \
    -DQXSLIB_BUILD_JOURNAL=OFF \
    -DQXSLIB_BUILD_DECIMAL=OFF \
    -DQXSLIB_BUILD_MONEY=OFF \
    -DQXSLIB_BUILD_MATH=OFF \
    -DQXSLIB_BUILD_CRYPTO=OFF \
    -DQXSLIB_BUILD_ENCODING=OFF \
    -DQXSLIB_BUILD_CONCURRENCY=OFF \
    -DQXSLIB_BUILD_PROCESS=OFF \
    -DQXSLIB_BUILD_METRICS=OFF \
    -DQXSLIB_BUILD_HEALTH=OFF \
    -DQXSLIB_BUILD_CLI=OFF \
    -DQXSLIB_BUILD_RUNTIME=OFF

cmake --build build/websocket-only
ctest --test-dir build/websocket-only --output-on-failure
```

### Сборка только Core, Net и Server

```bash
cmake -S . -B build/server-only \
    -G Ninja \
    -DCMAKE_BUILD_TYPE=Debug \
    -DQXSLIB_BUILD_TESTS=ON \
    -DQXSLIB_BUILD_JSON=OFF \
    -DQXSLIB_BUILD_LOG=OFF \
    -DQXSLIB_BUILD_NET=ON \
    -DQXSLIB_BUILD_HTTP=OFF \
    -DQXSLIB_BUILD_WEBSOCKET=OFF \
    -DQXSLIB_BUILD_SERVER=ON \
    -DQXSLIB_BUILD_POSTGRES=OFF \
    -DQXSLIB_BUILD_SQLITE=OFF \
    -DQXSLIB_BUILD_JOURNAL=OFF \
    -DQXSLIB_BUILD_DECIMAL=OFF \
    -DQXSLIB_BUILD_MONEY=OFF \
    -DQXSLIB_BUILD_MATH=OFF \
    -DQXSLIB_BUILD_CRYPTO=OFF \
    -DQXSLIB_BUILD_ENCODING=OFF \
    -DQXSLIB_BUILD_CONCURRENCY=OFF \
    -DQXSLIB_BUILD_PROCESS=OFF \
    -DQXSLIB_BUILD_METRICS=OFF \
    -DQXSLIB_BUILD_HEALTH=OFF \
    -DQXSLIB_BUILD_CLI=OFF \
    -DQXSLIB_BUILD_RUNTIME=OFF
cmake --build build/server-only --parallel 1
ctest --test-dir build/server-only --output-on-failure
```

### Параметры CMake

| Параметр | Назначение |
|---|---|
| QXSLIB_BUILD_TESTS | Сборка автоматических тестов |
| QXSLIB_BUILD_JSON | Сборка JSON и Config |
| QXSLIB_BUILD_LOG | Сборка журналирования |
| QXSLIB_BUILD_NET | Сборка сетевого ядра |
| QXSLIB_BUILD_HTTP | Сборка асинхронного HTTP Client (требует Net) |
| QXSLIB_BUILD_WEBSOCKET | Сборка асинхронного WebSocket Client (требует Net) |
| QXSLIB_BUILD_SERVER | HTTP/WS Server через TCP/TLS/Unix (требует Net) |
| QXSLIB_BUILD_POSTGRES | PostgreSQL и общий DB слой |
| QXSLIB_BUILD_SQLITE | SQLite и общий DB слой |
| QXSLIB_BUILD_JOURNAL | Устойчивый журнал (требует SQLite) |
| QXSLIB_BUILD_DECIMAL | Точная десятичная арифметика |
| QXSLIB_BUILD_MONEY | Asset, Money, Price (требует Decimal) |
| QXSLIB_BUILD_MATH | Checked arithmetic и статистика |
| QXSLIB_BUILD_CRYPTO | OpenSSL EVP криптография |
| QXSLIB_BUILD_ENCODING | HEX, Base64, Base64URL, percent-encoding |
| QXSLIB_BUILD_CONCURRENCY | Bounded Pool, Scheduler, Control |
| QXSLIB_BUILD_PROCESS | Linux child process, signals |
| QXSLIB_BUILD_METRICS | Counter/Gauge/Histogram, Prometheus |
| QXSLIB_BUILD_HEALTH | Liveness, Readiness, TTL |
| QXSLIB_BUILD_CLI | CLI11 service options and parse |
| QXSLIB_BUILD_RUNTIME | Lifecycle, shutdown and rollback |

При самостоятельной сборке QXSLib эти параметры
включены по умолчанию.

При подключении QXSLib к другому CMake-проекту
дополнительные компоненты и тесты по умолчанию отключены.

Приложение самостоятельно выбирает необходимые компоненты.
HTTP=ON, WEBSOCKET=ON либо SERVER=ON при NET=OFF — ошибка конфигурации,
а не неявное включение Net. JOURNAL=ON при SQLITE=OFF и MONEY=ON при DECIMAL=OFF также ошибки.
RUNTIME=ON требует CONCURRENCY=ON, METRICS=ON, HEALTH=ON.
CLI требует CLI11 >= 2.4, Process — Linux/glibc >= 2.34.
При сборке HTTP tests нужны Python3 и openssl CLI; Python h2 нужен
для теста HTTP/2. WebSocket и Server tests требуют только Python3 stdlib и openssl CLI.
PostgreSQL tests требуют Python3/openssl CLI; postgres_real дополнительно требует
initdb/pg_ctl/postgres и непривилегированного пользователя.
Decimal oracle использует Python3 stdlib, Crypto RSA fixture — Python3 и openssl CLI.
Эти тестовые зависимости не нужны потребителю библиотеки.

## Доступные компоненты

| Компонент | CMake target | Назначение |
|---|---|---|
| Version | QXS::core | Версия библиотеки |
| Error | QXS::core | Общие технические коды ошибок |
| Result | QXS::core | Результаты операций на основе std::expected |
| Time | QXS::core | UTC, RFC 3339 и проверяемые операции со временем |
| Filesystem | QXS::core | Ограниченное чтение и атомарная запись файлов |
| Secrets | QXS::core | Безопасное чтение приватных файлов |
| JSON | QXS::json | Строгий JSON-парсинг на основе Boost.JSON |
| Config | QXS::config | Загрузка и проверка конфигураций |
| Log | QXS::log | Синхронное и асинхронное структурированное журналирование |
| Net | QXS::net | URL, IP policy, DNS, TLS, deadline, cancellation, backoff и rate limiting |
| HTTP | QXS::http | Асинхронный libcurl Multi, HTTP/1.1, HTTP/2, TLS, bounded admission |
| WebSocket | QXS::websocket | Beast/Asio, WS/WSS, bounded queue, heartbeat, reconnect |
| Server | QXS::server | HTTP/1.1 и WebSocket поверх TCP, TLS/mTLS, Unix socket, bounded I/O |
| DB | QXS::db | Ошибки, параметры, RAII-транзакции, bounded pool и миграции |
| PostgreSQL | QXS::postgres | libpq, Unix/TLS, parameterized SQL |
| SQLite | QXS::sqlite | SQLite C API, WAL/FULL, parameters и cancellation |
| Journal | QXS::journal | Устойчивый opt-in журнал неоднозначных операций |
| Decimal | QXS::decimal | 38 значащих цифр, scale 0..38, явное rounding |
| Money | QXS::money | Asset-safe amount, Price, fee и quantization |
| Math | QXS::math | Checked integers, Welford/Chan, covariance, EMA, rolling moments |
| Crypto | QXS::crypto | SHA-2/SHA-3, HMAC, RSA, Ed25519, CSPRNG, AES-256-GCM |
| Encoding | QXS::encoding | Строгие HEX/Base64/Base64URL и percent codecs |
| Concurrency | QXS::concurrency | Bounded Pool, Scheduler, Control |
| Process | QXS::process | Linux child process, signals |
| Metrics | QXS::metrics | Counter/Gauge/Histogram, Prometheus |
| Health | QXS::health | Liveness, Readiness, TTL |
| CLI | QXS::cli | CLI11 service options and parse |
| Runtime | QXS::runtime | Lifecycle, shutdown and rollback |

## Зависимости компонентов

| CMake target | Зависимости |
|---|---|
| QXS::core | Стандартная библиотека C++23, Linux |
| QXS::json | QXS::core, Boost.JSON |
| QXS::config | QXS::json |
| QXS::log | QXS::core, spdlog, Threads |
| QXS::net | QXS::core, Boost.URL, Boost.Asio, OpenSSL, Threads |
| QXS::http | QXS::net, libcurl >= 8.10 (OpenSSL 3 backend), Threads |
| QXS::websocket | QXS::net, Boost.Beast (header-only) |
| QXS::server | QXS::net, Boost.Beast (header-only), Linux Unix sockets |
| QXS::db | QXS::core, Threads, OpenSSL Crypto >= 3.0 |
| QXS::postgres | QXS::db, libpq >= 14 |
| QXS::sqlite | QXS::db, SQLite >= 3.37 |
| QXS::journal | QXS::sqlite |
| QXS::decimal | QXS::core, Boost.Multiprecision headers >= 1.83 |
| QXS::money | QXS::decimal |
| QXS::math | QXS::core |
| QXS::crypto | QXS::core, OpenSSL Crypto >= 3.0 |
| QXS::encoding | QXS::core |
| QXS::concurrency | QXS::core, Threads |
| QXS::process | QXS::core, Threads, Linux/glibc >= 2.34 |
| QXS::metrics | QXS::core, Threads |
| QXS::health | QXS::core, Threads |
| QXS::cli | QXS::core, CLI11 >= 2.4 |
| QXS::runtime | QXS::concurrency, QXS::metrics, QXS::health |

Дополнительные компоненты не должны создавать
ненужные зависимости между собой.

В частности:

- Log не зависит от JSON, Config или Net.
- Net не зависит от JSON, Config или Log.
- JSON и Config не зависят от Log или Net.
- Core не зависит от дополнительных компонентов.
- HTTP не зависит от JSON, Config или Log.
- Net не зависит от HTTP, WebSocket, Server и libcurl.
- WebSocket не зависит от HTTP, libcurl, JSON, Config или Log.
- Server не зависит от клиентских HTTP/WS, libcurl, JSON, Config или Log.
- PostgreSQL и SQLite независимы, DB не требует сетевых компонентов или Boost.
- Journal требует только SQLite и его транзитивные зависимости.
- Decimal не зависит от compiled Boost libraries, Money зависит только от Decimal.
- Math и Encoding не требуют Boost, OpenSSL или DB.
- Crypto не требует Net/TLS, Encoding, JSON, DB или других дополнительных модулей.

- Concurrency, Process, Metrics и Health не зависят от Net, DB, Boost, JSON или Log.
- Runtime координирует Concurrency, Metrics, Health; CLI и Process необязательны.

Компоненты собираются в отдельные статические библиотеки.

## Подключение к приложению

При подключении исходников QXSLib через CMake:

```cmake
add_subdirectory(path/to/QXSLib)

target_link_libraries(
    application
    PRIVATE
        QXS::core
)
```

Тесты QXSLib при подключении к другому проекту по умолчанию
не собираются.

Для production-интеграции через FetchContent необходимо
фиксировать проверенный commit SHA.

### Подключение нескольких компонентов

```cmake
set(QXSLIB_BUILD_TESTS OFF)

set(QXSLIB_BUILD_JSON ON)

set(QXSLIB_BUILD_LOG ON)

set(QXSLIB_BUILD_NET ON)

set(QXSLIB_BUILD_HTTP ON)

set(QXSLIB_BUILD_WEBSOCKET ON)

set(QXSLIB_BUILD_SERVER ON)

set(QXSLIB_BUILD_POSTGRES ON)
set(QXSLIB_BUILD_SQLITE ON)
set(QXSLIB_BUILD_JOURNAL ON)
set(QXSLIB_BUILD_DECIMAL ON)
set(QXSLIB_BUILD_MONEY ON)
set(QXSLIB_BUILD_MATH ON)
set(QXSLIB_BUILD_CRYPTO ON)
set(QXSLIB_BUILD_ENCODING ON)
set(QXSLIB_BUILD_CONCURRENCY ON)
set(QXSLIB_BUILD_PROCESS ON)
set(QXSLIB_BUILD_METRICS ON)
set(QXSLIB_BUILD_HEALTH ON)
set(QXSLIB_BUILD_CLI ON)
set(QXSLIB_BUILD_RUNTIME ON)

add_subdirectory(path/to/QXSLib)

target_link_libraries(
    application
    PRIVATE
        QXS::config
        QXS::log
        QXS::net
        QXS::http
        QXS::websocket
        QXS::server
        QXS::postgres
        QXS::sqlite
        QXS::journal
        QXS::money
        QXS::math
        QXS::crypto
        QXS::encoding
        QXS::process
        QXS::cli
        QXS::runtime
)
```

Отдельно подключать QXS::core в этом случае не требуется.

Обязательные транзитивные зависимости автоматически
передаются приложению средствами CMake.

## Контракты фундаментального ядра

### Error и Result

Ожидаемые ошибки возвращаются через std::error_code
и std::expected.

Системные ошибки Linux сохраняются в стандартной категории.

Общие ошибки QXSLib относятся к категории qxs.core.

Ошибки выделения памяти могут распространяться
в виде стандартных исключений.

### Time

UtcTime представляет Unix-время с точностью до микросекунд.

Поддерживается строгий профиль RFC 3339:

- Известное смещение UTC обязательно.
- До шести цифр дробной части секунды.
- Допустимые UTC-годы: 0001–9999.
- Високосные секунды не поддерживаются.
- Неизвестное смещение -00:00 отклоняется.
- Не выполняется скрытое округление входных данных.

Формат вывода:

YYYY-MM-DDTHH:MM:SS.ffffffZ

Для тайм-аутов и измерения интервалов необходимо
использовать std::chrono::steady_clock.

checked_shift проверяет переполнение представления времени,
но не ограничивает результат календарным диапазоном RFC 3339.

### Filesystem

read_file читает обычные файлы с обязательным ограничением размера.

Данные возвращаются без преобразования, включая нулевые байты.

Обычные файловые операции предназначены для доверенных
путей и каталогов. Они не являются файловой песочницей.

atomic_write_file создаёт временный файл в родительском каталоге,
синхронизирует содержимое, атомарно заменяет запись каталога
и синхронизирует каталог.

Новый файл получает разрешения не шире 0600.

Существующие символические ссылки заменяются,
а не используются как пути назначения записи.

Операция предназначена для локальных файловых систем,
поддерживающих соответствующую семантику rename и fsync.

Ошибка durability_uncertain означает, что замена имени уже
произошла, но устойчивость изменения после аварийного
отключения не подтверждена.

Функция не обеспечивает блокировки нескольких писателей,
сохранения прежних метаданных или транзакций нескольких файлов.

При аварийном завершении процесса до rename временный файл
может остаться в родительском каталоге.

### Secrets

read_secret_file принимает абсолютный путь.

Символические ссылки и компоненты "." и ".." запрещены.

Проверяются владельцы и разрешения родительских каталогов.

Файл должен принадлежать effective UID процесса,
быть обычным файлом, иметь одну жёсткую ссылку
и не предоставлять доступ группе или другим пользователям.

Размер по умолчанию ограничен 64 КиБ.

Содержимое возвращается без автоматического удаления пробелов,
переносов строк или других преобразований.

Компонент не является защищённым хранилищем памяти
и не гарантирует уничтожения всех копий секрета в памяти.

Секреты запрещено сохранять в Git и выводить в журналы.

## JSON и конфигурации

Компоненты JSON и Config используют Boost.JSON.

При самостоятельной сборке QXSLib они включены по умолчанию.

При подключении QXSLib как зависимости компоненты JSON
и Config включаются явно:

```cmake
set(QXSLIB_BUILD_JSON ON)

add_subdirectory(path/to/QXSLib)

target_link_libraries(
    application
    PRIVATE
        QXS::config
)
```

Минимальная проверенная версия интерфейсов Boost.JSON — 1.83.

### Строгий JSON

parse_json и load_json используют Boost.JSON для разбора
синтаксиса и построения DOM.

Перед построением DOM выполняется SAX-валидация:

- Проверка дублирующихся декодированных ключей.
- Ограничение размера исходного документа.
- Ограничение глубины вложенности.
- Ограничение количества JSON-значений.
- Ограничение длины декодированных строк и ключей.
- Отклонение некорректного Unicode.
- Отклонение нестандартных JSON-расширений.
- Отклонение нечисловых и бесконечных представлений double.

Лимиты по умолчанию:

| Параметр | Значение |
|---|---:|
| Размер документа | 4 МиБ |
| Глубина | 32 |
| Количество значений | 100 000 |
| Размер декодированной строки | 1 МиБ |
| Размер декодированного ключа | 4 КиБ |

Допустимая настройка глубины: от 1 до 128 включительно.

Корневое значение и контейнеры учитываются в количестве узлов.

Имена полей отдельно не считаются.

Размер строк измеряется в декодированных байтах UTF-8.

Лимиты ограничивают входные данные и структуры документа,
но не являются точным лимитом потребления памяти процесса.

### Числовая точность

Boost.JSON представляет числа через int64_t, uint64_t и double.

Дробные числа и слишком большие целые числа могут иметь
приближённое представление double.

Режим number_precision::precise повышает точность
преобразования в double, но не обеспечивает точной
десятичной арифметики.

Исходные финансовые данные, для которых необходимо
сохранить точное текстовое представление, должны
храниться отдельно от JSON DOM.

Запрещено использовать повторную сериализацию DOM
как гарантированно неизменённое представление ответа биржи.

### Конфигурации

parse_config и load_config требуют, чтобы корневым
значением JSON был объект.

validate_fields проверяет один уровень объекта:

- Обязательные поля.
- Необязательные поля.
- Типы значений.
- Неизвестные поля.
- Корректность самой схемы.

Для вложенных объектов применяется отдельная схема.

Необязательное поле может отсутствовать.

Присутствующее поле должно соответствовать заявленному типу.

integer_as_int64 и integer_as_uint64 проверяют представимость
целого числа и прикладной диапазон до преобразования.

Не выполняются автоматические преобразования строк,
логических значений и double в целые числа.

Пример:

```cpp
constexpr std::array rules{
    qxs::FieldRule{
        "enabled",
        qxs::FieldType::boolean
    },

    qxs::FieldRule{
        "port",
        qxs::FieldType::integer
    }
};
```

Специфические ограничения приложения, значения по умолчанию,
проверки вложенных структур и зависимости между полями
определяются самим приложением.

Библиотека не применяет настройки автоматически
и не изменяет существующее состояние приложения.

### Ошибки

Дополнительные ошибки относятся к категории qxs.json.

Синтаксические ошибки Boost.JSON сохраняют исходную категорию,
за исключением унифицированных ошибок ресурсных ограничений.

Ошибки чтения файлов сохраняются без изменений.

FieldIssue содержит код ошибки и имя соответствующего поля.

Недоверенные имена полей и содержимое конфигураций
не должны выводиться в журналы без обработки.

### Безопасность

Обычная загрузка JSON и Config использует qxs::read_file
и предназначена для доверенного дерева каталогов.

Для секретных файлов необходимо использовать
qxs::read_secret_file и затем parse_config или parse_json.

Не следует хранить API-ключи и другие секреты
в публичных конфигурационных файлах.

Возвращённые JSON-объекты владеют своим содержимым
и не зависят от времени жизни исходного текста.

## Журналирование

Компонент QXS::log предоставляет синхронное и асинхронное
структурированное журналирование на основе spdlog.

Основной режим для сервисов — асинхронный.

Поддерживаются:

- Независимые ограниченные thread pools.
- Общие пулы для нескольких логгеров.
- Три политики переполнения очереди.
- Потокобезопасные уровни журналирования.
- Безопасные типизированные диагностические поля.
- Явная классификация PublicText и Redacted.
- Защита от внедрения управляющих последовательностей.
- Ограничение повторяющихся событий.
- Счётчики потерь и ошибок.
- UTC с микросекундной точностью.
- Управляемое завершение drain, join и flush.

Компонент не изменяет глобальный логгер spdlog
и не требует Boost.JSON.

### Подключение

```cmake
set(QXSLIB_BUILD_LOG ON)

add_subdirectory(path/to/QXSLib)

target_link_libraries(
    application
    PRIVATE
        QXS::log
)
```

### Политики переполнения

Поддерживаются три политики:

- block — ожидание свободного места в очереди.
- overrun_oldest — вытеснение старых записей.
- discard_new — отклонение новых записей при переполнении.

Выбор политики определяется требованиями приложения.

Успешная отправка сообщения в асинхронный логгер
не гарантирует его физической записи.

Потери при переполнении учитываются отдельными счётчиками.

### Безопасность журналирования

Приложение должно явно классифицировать данные,
передаваемые в журналирование.

PublicText обозначает данные, разрешённые для публикации.

Redacted используется для обозначения скрытого значения.

Запрещено передавать секреты как PublicText.

В частности, запрещено журналировать:

- API-ключи.
- API secrets.
- Пароли.
- Токены авторизации.
- Приватные ключи.
- Seed phrases.
- Необработанные заголовки Authorization.
- Полные URL с чувствительными query parameters.

Подробные контракты, гарантии, ограничения и правила
эксплуатации описаны в [документации Log](docs/log.md).

## Сетевое ядро

Компонент QXS::net предоставляет общий технический фундамент
для сетевых приложений.

Он используется в HTTP Client и предназначен для повторного
использования в WebSocket Client и серверных компонентах QXSLib.

Поддерживаются:

- Строгий разбор URL на основе Boost.URL.
- IPv4 и IPv6.
- Проверка публичных и доверенных endpoints.
- Проверка разрешённых IP-адресов и портов.
- Асинхронный DNS resolver на Boost.Asio.
- Ограничение незавершённых DNS-операций.
- Безопасная настройка клиентского TLS.
- Проверка сертификатов, DNS SAN и IP SAN.
- Абсолютные монотонные дедлайны.
- Отмена операций через std::stop_token.
- Exponential backoff.
- Full jitter и equal jitter.
- Потокобезопасный целочисленный token bucket.
- Взвешенная стоимость запросов.

Компонент не зависит от JSON, Config или Log.

### Подключение

```cmake
set(QXSLIB_BUILD_NET ON)

add_subdirectory(path/to/QXSLib)

target_link_libraries(
    application
    PRIVATE
        QXS::net
)
```

### URL

Поддерживаются схемы:

- HTTP.
- HTTPS.
- WS.
- WSS.

URL разбирается средствами Boost.URL.

Дополнительно применяется строгий сетевой профиль,
предназначенный для уменьшения неоднозначности
между URL-парсерами, DNS resolver и транспортами.

Максимальный размер URL — 8192 байта.

Поддерживается ASCII URI.

Unicode-домены должны предварительно преобразовываться
в ASCII A-label представление.

Unicode path и query должны быть percent-encoded.

Запрещены:

- Userinfo.
- Fragment.
- Управляющие символы.
- Необработанные пробелы.
- Percent-encoded hostname.
- Неоднозначные числовые представления IPv4.
- IPv6 zone ID.
- Некорректные порты.

Схема и DNS hostname приводятся к нижнему регистру ASCII.

Encoded path и query сохраняются без изменения
порядка параметров или percent-encoding.

Полное содержимое URL может включать чувствительные данные
и не предназначено для автоматического журналирования.

### Endpoint policy

Поддерживаются две основные политики:

- public_only.
- trusted_origin.

public_only предназначена для недоверенных публичных URL.

По умолчанию допускаются только HTTPS и WSS
со стандартными портами.

HTTP и WS требуют явного разрешения.

trusted_origin предназначена для заранее утверждённых
приложением сетевых назначений.

Проверяется точное совпадение:

- Схемы.
- Имени хоста.
- Эффективного порта.

Непубличные адреса требуют явного разрешения.

Не предоставляется общее разрешение
на подключение ко всем приватным сетям.

Доверенная политика должна формироваться
из доверенной конфигурации приложения.

### DNS

DnsResolver использует системную инфраструктуру Boost.Asio.

Приложение самостоятельно предоставляет executor.

Каждая DNS-операция имеет собственный resolver,
strand и таймер дедлайна.

Количество незавершённых операций ограничено.

По умолчанию разрешены 64 операции.

Копии DnsResolver используют общее ограничение admission.

Отмена одной DNS-операции не отменяет остальные.

IP literal обрабатывается без дополнительного DNS lookup.

Проверяются все полученные IP-адреса.

При обнаружении запрещённого адреса
отклоняется весь результат разрешения имени.

Отмена или тайм-аут могут завершить логическую операцию
раньше фактического завершения системного DNS lookup.

Немедленное физическое прерывание системного resolver
не гарантируется.

Библиотека не создаёт собственный DNS cache
с искусственно назначенным TTL.

### Проверка сетевого назначения

ResolvedEndpoint связывает исходный URL
с проверенным списком IP-адресов и портов.

Политики проверки URL и DNS сами по себе
не гарантируют защиту от DNS rebinding.

Транспортный компонент обязан подключаться
только к проверенному IP и порту.

Исходное имя хоста сохраняется
для HTTP Host, TLS SNI и проверки сертификатов.

При redirect, использовании proxy
и повторном использовании соединений
необходимо сохранять соответствующие гарантии безопасности.

Классификация IP-адресов не является гарантией
фактической публичной маршрутизации.

Дополнительные сетевые ограничения могут обеспечиваться
инфраструктурой и операционной системой.

### TLS

Клиентский TLS использует OpenSSL через Boost.Asio.

Основные требования:

- Минимальная версия TLS 1.2.
- Поддержка TLS 1.3.
- Обязательная проверка цепочки сертификатов.
- Системное CA-хранилище или явно заданный CA bundle.
- Проверка ожидаемого DNS-имени или IP-адреса.
- Обязательный Subject Alternative Name.
- Запрет устаревшего Common Name fallback.
- Запрет частичных wildcard.
- Отключение TLS compression и renegotiation.

Для DNS hostname устанавливается SNI.

Для IP literal используется проверка iPAddress SAN.

Отключение проверки сертификатов не поддерживается.

Системное окружение OpenSSL и явно заданные CA-файлы
считаются доверенной конфигурацией приложения.

Клиентский TLS-контекст не должен изменяться
конкурентно с его использованием.

### Deadline и cancellation

Deadline представляет абсолютную отметку
std::chrono::steady_clock.

Один дедлайн может передаваться между несколькими
последовательными стадиями сетевой операции.

Дедлайн не продлевается автоматически.

Для отмены используется стандартный std::stop_token.

Конкретный транспорт обязан связать stop_token
со своим механизмом отмены I/O.

Deadline и stop_token сами по себе
не прерывают произвольную системную операцию.

### Backoff и jitter

Backoff вычисляет экспоненциально увеличивающиеся
интервалы с заданным максимальным пределом.

Вычисление выполняется с защитой от переполнения.

Поддерживаются:

- none.
- full.
- equal.

Генератор случайных чисел предоставляет приложение.

Backoff определяет задержку, но не принимает
решение о допустимости повторного запроса.

Сетевой тайм-аут не подтверждает,
что удалённый сервер не выполнил операцию.

Автоматические повторные запросы с побочными эффектами
требуют отдельного прикладного контракта.

### Rate limiting

RateLimiter реализует потокобезопасный token bucket.

Поддерживаются:

- Настраиваемая частота пополнения.
- Настраиваемая ёмкость bucket.
- Взвешенная стоимость операций.
- Полное или пустое начальное состояние.
- Частота меньше одного токена в секунду.
- Целочисленная арифметика.
- Сохранение дробного остатка токенов.
- Расчёт времени до следующей возможной попытки.

RateLimiter не создаёт собственные рабочие потоки
и не блокирует поток в ожидании появления токенов.

Возвращаемый retry_after не является резервированием
будущего сетевого запроса.

Token bucket не заменяет документированные
fixed-window, rolling-window и provider-specific quotas.

Правила конкретного поставщика должны определяться
его официальной документацией.

### Документация

Подробные контракты, гарантии, ограничения и правила
эксплуатации описаны в [документации Net](docs/net.md).

## Асинхронный HTTP Client

QXS::http использует libcurl Multi и существующее сетевое ядро.
Один долгоживущий Client обрабатывает конкурентные операции с
ограниченными ресурсами; отдельный процесс не требуется.

Основные возможности:

- HTTP/1.1 и HTTP/2 multiplexing при наличии поддержки runtime.
- GET, HEAD, POST, PUT, PATCH, DELETE, OPTIONS, бинарные payloads.
- Сохранение encoded request target и исходного response body.
- Ограничение числа запросов, заголовков, body и общего admission.
- Проверка policy/DNS, подключение к проверенному числовому endpoint,
  дополнительная проверка peer перед отправкой, включая reuse.
- TLS >= 1.2, доверенные CA, строгие DNS/IP SAN, отдельный trust scope.
- Ограниченный connection cache и безопасное повторное использование.
- Абсолютный deadline, stop_token, остановка, drain и join.
- Контролируемые GET/HEAD redirects, выключенные по умолчанию.
- Раздельные HTTP responses, transport failures и admission errors.
- Delivery uncertainty, запрет повторного допуска внутри одной попытки.
- Потокобезопасная статистика и диагностические метрики без логирования секретов.

```cmake
set(QXSLIB_BUILD_NET ON)
set(QXSLIB_BUILD_HTTP ON)
add_subdirectory(path/to/QXSLib)
target_link_libraries(application PRIVATE QXS::http)
```

Не включать автоматические повторы торговых операций. HTTP transport
не может гарантировать exactly-once на удалённом сервере. Default
policy предназначена для публичных HTTPS endpoints; trusted origins
задаются только из доверенной конфигурации приложения.

Полные контракты, ограничения, пример C++23 и официальные источники:
[документация HTTP](docs/http.md).

## Асинхронный WebSocket Client

QXS::websocket реализует RFC 6455 поверх TCP/TLS на Boost.Beast и Boost.Asio.
Приложение предоставляет executor; один Client обслуживает несколько
подключений через общий strand, DNS admission и TLS context.

- WS/WSS, строгая URL/endpoint policy, проверенные IP, TLS >= 1.2 и SAN.
- Владеющие текстовые и бинарные messages, строгий исходящий UTF-8.
- Ограниченные очереди, deadline и индивидуальная/общая отмена.
- Обработка fragmentation, protocol ping/pong, idle watchdog.
- Graceful close handshake, abort, drain внешнего executor.
- Reconnect с bounded Backoff/jitter, новое поколение на каждую попытку.
- Запрет replay команд старого поколения; delivery uncertainty.
- Потокобезопасный snapshot статистики и структурированные события.
- Без HTTP/libcurl, JSON/Log, отдельного потока на socket или обязательной БД.

```cmake
set(QXSLIB_BUILD_NET ON)
set(QXSLIB_BUILD_WEBSOCKET ON)
add_subdirectory(path/to/QXSLib)
target_link_libraries(application PRIVATE QXS::websocket)
```

Прикладная авторизация, подписки, подтверждения доставки и heartbeat бирж
не подменяются универсальным транспортом. Не ожидать completion на strand.
Полные контракты и ограничения: [docs/websocket.md](docs/websocket.md).

## Асинхронный Server

`QXS::server` — модуль для сервисных HTTP API и двунаправленных WebSocket
потоков. Один listener обслуживает TCP, TLS либо локальный Unix domain socket;
несколько listeners могут использовать один внешний Asio executor.

- HTTP/1.1: ограниченные parser/body/header, последовательный keep-alive,
  binary body, HEAD, однократный межпоточный Reply и application deadline.
- WS: явная авторизация upgrade, выбранный subprotocol, text/binary,
  server push, bounded queue, idle ping/pong, close handshake.
- TLS >= 1.2, опциональный обязательный mTLS, SHA-256 identity сертификата.
- Unix: default 0700/0600; явный group profile 0750/0710 + 0660 и UID allowlist, SO_PEERCRED, inode-safe cleanup.
- Глобальный/per-IP admission, лимиты буферов, таймеры, drain/abort и статистика.
- C++23 coroutines через Asio awaitable; без отдельного потока на соединение.

```cmake
set(QXSLIB_BUILD_NET ON)
set(QXSLIB_BUILD_SERVER ON)
add_subdirectory(path/to/QXSLib)
target_link_libraries(application PRIVATE QXS::server)
```

Это ограниченный сервисный HTTP/1.1 профиль, а не reverse proxy или
универсальный web framework: принимается Content-Length, но не chunked,
trailers, Expect, HTTP/2 или HTTP/3; никаких автоматических распаковок.
Unix и TCP/TLS являются транспортами HTTP/WS, а не отдельным raw RPC API.
Приложение отвечает за авторизацию, маршруты, Origin/Host allowlist,
обработку бизнес-данных и ограничение собственных worker queues.
Полные контракты: [docs/server.md](docs/server.md).

## Хранение данных

QXS::db автоматически подключается при выборе PostgreSQL или SQLite.
Session и Transaction move-only, эксклюзивные; Pool потокобезопасен,
ограничивает connections/waiters, поддерживает deadline/stop и drain.
DB-операции выполняются на отдельных workers приложения, не на Asio strand.
Необходимы доверенный SQL и отдельные bind parameters. Один вызов = один
statement; persistent prepared cache/ORM не вводятся. NUMERIC PostgreSQL
возвращается точным текстом. Ошибка после dispatch может быть неопределённой.

- PostgreSQL: libpq nonblocking exchange, numeric hostaddr + TLS verify-full
  для TCP, Unix socket, single-row results, DISCARD ALL при checkout.
- SQLite: приватный каталог 0700, WAL, FULL, FK, defensive, authorizer,
  progress/busy handler, лимиты результатов.
- Opt-in миграции: непрерывные versions, SHA-256, DB lock, атомарный commit.
- Journal: файловая SQLite, атомарный intent + metadata, reserve/CAS или begin, NOT_SENT, unresolved pagination и terminal retention; никаких blind retries и секретных payloads.

```cmake
# Для локального журнала без Net/HTTP/Boost/libpq:
set(QXSLIB_BUILD_SQLITE ON)
set(QXSLIB_BUILD_JOURNAL ON)
add_subdirectory(path/to/QXSLib)
target_link_libraries(application PRIVATE QXS::journal)
```

Полный публичный контракт, примеры, ограничения и выбор API:
[docs/database.md](docs/database.md).

## Математика и криптография

Decimal — точный value type без float/double и автоматической потери
точности. 38 цифр коэффициента и scale 0..38 после нормализации.
Промежуточный целочисленный расчёт — fixed checked 512-bit Boost.Multiprecision.
Все ожидаемые ошибки доступны через Result; округление явно задаётся
в каждом неточном расчёте. Есть conversion в int64 ticks, проверка и
округление кратности tick/lot. PostgreSQL NUMERIC сохраняется текстом.

Money различает идентификаторы активов и направление Price (quote/base),
защищает от случайного смешения единиц, вычисляет точную сумму и комиссию.
Math предоставляет проверяемые операции над целыми, Welford/Chan, covariance,
корреляцию, OLS, EMA и bounded rolling window. Статистика приближённая,
не предназначена для ledger и точного финансового учёта.

Crypto использует OpenSSL EVP: SHA-256/512, SHA3-256 (не Keccak), HMAC,
RSA PKCS#1/PSS, Ed25519, CSPRNG, move-only Secret и AES-256-GCM.
Никаких собственных криптографических алгоритмов, API signing схем
конкретных поставщиков или автоматического журналирования секретов.
Encoding — строгие HEX, Base64, Base64URL и percent-encoding.

Полный контракт и примеры: [docs/math_crypto.md](docs/math_crypto.md).

## Эксплуатационная инфраструктура

Concurrency: bounded FIFO Pool (move-only tasks, shared futures, stop tokens,
absolute deadlines), Scheduler (one-shot, fixed delay, fixed rate skip,
no overlap). Задачи выполняются на workers, не на timer thread. Отмена
кооперативная; join не обещает hard timeout.

Process: Linux posix_spawn с явными argv/env, /dev/null stdin, bounded
stdout/stderr, закрытием fd, process group, TERM/KILL и reap. Signals:
signalfd с маской, установленной до worker threads. CLI: CLI11 >=2.4,
общие сервисные options, безопасная диагностика parse errors.

Metrics: bounded integer counter/gauge/histogram, согласованный snapshot,
Prometheus text 0.0.4. Health: liveness/readiness, scopes, TTL, status.
Runtime координирует startup/rollback, readiness off, scheduler stop,
reverse quiesce, pool drain/cancel/join, reverse cleanup. Не владеет чужим
Asio executor, не добавляет HTTP endpoints и не меняет global settings.

Полный контракт: [docs/operations.md](docs/operations.md).

## Документация компонентов

| Компонент | Документация |
|---|---|
| Log | [docs/log.md](docs/log.md) |
| Net | [docs/net.md](docs/net.md) |
| HTTP | [docs/http.md](docs/http.md) |
| WebSocket | [docs/websocket.md](docs/websocket.md) |
| Server | [docs/server.md](docs/server.md) |
| DB/PostgreSQL/SQLite/Journal | [docs/database.md](docs/database.md) |
| Decimal/Money/Math/Crypto/Encoding | [docs/math_crypto.md](docs/math_crypto.md) |
| Concurrency/Process/Metrics/Health/CLI/Runtime | [docs/operations.md](docs/operations.md) |

## Автоматическое тестирование

Тесты библиотеки выполняются средствами CTest.

Основные направления проверки:

- Функциональное тестирование.
- Негативное тестирование.
- Граничные значения.
- Проверка ресурсных ограничений.
- Конкурентное выполнение.
- Проверка времени жизни объектов.
- Проверка обработки ошибок.
- Проверка независимости компонентов.
- Проверка транзитивных зависимостей.
- Проверка подключения к внешним CMake-проектам.

Основные тестовые цели:

| Тест | Назначение |
|---|---|
| qxslib.core | Error, Result и Version |
| qxslib.foundation | Time, Filesystem и Secrets |
| qxslib.json_config | JSON и Config |
| qxslib.log | Журналирование |
| qxslib.net | URL, EndpointPolicy, DNS и управление операциями |
| qxslib.net_tls | TLS и проверка сертификатов |
| qxslib.http_plain | HTTP/1.1, методы, framing, limits, redirects, cancel, reuse |
| qxslib.http_tls | CA, SAN, SNI, policy, TLS reuse |
| qxslib.http_h2 | Реальный TLS ALPN и два HTTP/2 streams одного TCP |
| qxslib.http_dns | Управляемая смена DNS, смешанные ответы, политики, cancel/deadline |
| qxslib.websocket_plain | RFC 6455, frames, heartbeat, queues, deadlines, reconnect, shutdown |
| qxslib.websocket_tls | Реальные WSS, SAN, CA, SNI, Host, upgrade policy |
| qxslib.websocket_dns | DNS смена адресов, mixed answer, cancel, timeout |
| qxslib.server_plain | HTTP/WS, async Reply, keep-alive, limits, heartbeat, drain |
| qxslib.server_tls | HTTPS/WSS, CA/SAN, TLS shutdown |
| qxslib.server_mtls | Обязательный client cert, проверенная identity |
| qxslib.server_unix | Unix credentials, permissions, HTTP/WS и cleanup |
| qxslib.server_pressure | Активная запись под backpressure, timeout, abort |
| qxslib.postgres_wire | libpq protocol fixture, startup timeout, SQLSTATE, lost COMMIT |
| qxslib.postgres_real | Настоящий временный PG cluster, Unix/TLS, SQL, locks, pool, migrations |
| qxslib.sqlite | Реальная SQLite, transactions, busy, cancellation, pool, migrations |
| qxslib.journal | CAS, persistence, crash/reopen и reconciliation |
| qxslib.decimal | Точная арифметика, пределы и rounding |
| qxslib.decimal_oracle | 13 694 сверки с точной Python Fraction |
| qxslib.money | Asset-safe операции, Price, fee |
| qxslib.math | Checked arithmetic и устойчивая статистика |
| qxslib.crypto | SHA/HMAC/Ed25519/GCM known-answer и negative tests |
| qxslib.crypto_rsa | Двусторонняя RSA CLI interoperability, encrypted PKCS8 |
| qxslib.encoding | RFC 4648, canonical pad bits, byte roundtrip |
| qxslib.concurrency | Bounded Pool, Scheduler, Control, unit и negative tests |
| qxslib.process | Linux child process, signals, unit и negative tests |
| qxslib.metrics | Counter/Gauge/Histogram, Prometheus, unit и negative tests |
| qxslib.health | Liveness, Readiness, TTL, unit и negative tests |
| qxslib.cli | CLI11 service options and parse, unit и negative tests |
| qxslib.runtime | Lifecycle, shutdown and rollback, unit и negative tests |

HTTP tests используют исключительно локальные тестовые серверы.
HTTP/2 test сообщает skipped, если h2 отсутствует у runtime curl или
не установлен Python h2. Для полного прогона на целевой Ubuntu нужен
`python3-h2`, а не внешний сервис.

postgres_real skipped при отсутствии server binaries или root. Для полного
приёмочного теста требуется successful postgres_real, не skipped. Fixture
создаёт и уничтожает свой отдельный временный cluster.

Дополнительно используются:

- AddressSanitizer.
- UndefinedBehaviorSanitizer.
- ThreadSanitizer.
- Повторное выполнение конкурентных тестов.
- Проверки при различных значениях umask.
- Независимые сборки дополнительных компонентов.

### Внешний потребитель Log

```bash
cmake -S tests/integration/consumer \
    -B build/external-consumer \
    -G Ninja \
    -DCMAKE_BUILD_TYPE=Release

cmake --build build/external-consumer

ctest --test-dir build/external-consumer --output-on-failure
```

### Внешний потребитель Net

```bash
cmake -S tests/integration/net_consumer \
    -B build/external-net-consumer \
    -G Ninja \
    -DCMAKE_BUILD_TYPE=Release

cmake --build build/external-net-consumer

ctest --test-dir build/external-net-consumer --output-on-failure
```

### Внешний потребитель HTTP

```bash
cmake -S tests/integration/http_consumer \
    -B build/external-http-consumer \
    -G Ninja \
    -DCMAKE_BUILD_TYPE=Release

cmake --build build/external-http-consumer

ctest --test-dir build/external-http-consumer --output-on-failure
```

### Внешний потребитель WebSocket

```bash
cmake -S tests/integration/websocket_consumer \
    -B build/external-websocket-consumer \
    -G Ninja \
    -DCMAKE_BUILD_TYPE=Release

cmake --build build/external-websocket-consumer
ctest --test-dir build/external-websocket-consumer --output-on-failure
```

### Внешний потребитель Server

```bash
cmake -S tests/integration/server_consumer \
    -B build/external-server-consumer \
    -G Ninja \
    -DCMAKE_BUILD_TYPE=Release
cmake --build build/external-server-consumer --parallel 1
ctest --test-dir build/external-server-consumer --output-on-failure
```

### Внешние потребители PostgreSQL, SQLite и Journal

```bash
for consumer in postgres_consumer sqlite_consumer journal_consumer; do
    cmake -S "tests/integration/$consumer" \
        -B "build/external-$consumer" -G Ninja -DCMAKE_BUILD_TYPE=Release && \
    cmake --build "build/external-$consumer" && \
    ctest --test-dir "build/external-$consumer" --output-on-failure || break
done
```

### Внешние потребители Decimal, Money, Math, Crypto, Encoding

```bash
for consumer in decimal_consumer money_consumer math_consumer crypto_consumer encoding_consumer; do
    cmake -S "tests/integration/$consumer" \
        -B "build/external-$consumer" -G Ninja -DCMAKE_BUILD_TYPE=Release && \
    cmake --build "build/external-$consumer" && \
    ctest --test-dir "build/external-$consumer" --output-on-failure || break
done
```

### Внешние потребители эксплуатационных компонентов

```bash
for consumer in concurrency_consumer process_consumer metrics_consumer health_consumer cli_consumer runtime_consumer; do
    cmake -S "tests/integration/$consumer" \
        -B "build/external-$consumer" -G Ninja -DCMAKE_BUILD_TYPE=Release && \
    cmake --build "build/external-$consumer" && \
    ctest --test-dir "build/external-$consumer" --output-on-failure || break
done
```

## Этап 12: сквозная интеграция и единая приёмка

Подробное описание: [docs/integration.md](docs/integration.md).
Полная standalone test configuration включает ещё три end-to-end теста
(39 CTest всего); TSan без JSON сохраняет два основных E2E сценария (37).
Пример `qxslib_example_service` использует CLI/config/secrets/log/runtime,
HTTP/WS Server, Worker Pool, SQLite/PostgreSQL ledger, Journal и Money.
Это локальное синтетическое приложение, не реальная торговая система.

Для внешнего приложения доступна opt-in опция `QXSLIB_BUILD_EXAMPLES`.
Все 23 публичные статические библиотеки остаются независимыми по своим
задокументированным зависимостям.

Общая приёмка после коммита всех исходников:

```bash
python3 scripts/acceptance.py --phase all --jobs 1
```

Логи и JUnit XML сохраняются в `build/acceptance/logs/`. Никаких skipped
тестов в принимаемой конфигурации. Не создавать release tag до успешной
приёмки и проверки неизменного commit. Для восстановления после ошибки
можно запустить одну фазу (`--phase debug`, `--phase asan` и т. п.).

## Статус разработки

| Этап | Компонент | Статус |
|---|---|---|
| 1 | Подготовка проекта | Завершён |
| 2 | Фундаментальное ядро: Error, Result, Time, Filesystem, Secrets | Завершён |
| 3 | JSON и конфигурации | Завершён |
| 4 | Асинхронное журналирование | Завершён |
| 5 | Сетевое ядро | Завершён |
| 6 | HTTP Client на libcurl Multi | Завершён |
| 7 | WebSocket Client на Boost.Beast и Boost.Asio | Завершён |
| 8 | Серверные компоненты HTTP/WS через TCP/TLS/Unix | Завершён |
| 9 | PostgreSQL, SQLite, транзакции, миграции и технические журналы | Код опубликован, приёмка отложена |
| 10 | Decimal, Money, Checked arithmetic, Statistics, Crypto, Encoding | Код опубликован, приёмка отложена |
| 11 | Concurrency, Scheduler, Process, Signals, Metrics, Health, CLI, Runtime | Реализован, приёмка отложена |
| 12 | Интеграция с приложениями и комплексная приёмка | Реализация подготовлена; общая приёмка не завершена |

По решению владельца этапы 9–12 вносятся до общей интеграционной
сборки и приёмочных тестов на целевой Ubuntu. Наличие кода в main
не означает, что отложенные тесты уже прошли.

Библиотека развивается по мере возникновения реальных
потребностей проектов QUAXIS.

Компоненты должны оставаться универсальными
и не содержать бизнес-логики конкретного приложения.

Для внешних интеграций необходимо предварительно
изучать актуальную официальную документацию
соответствующих библиотек и поставщиков API.

## QXSLib 0.2.0 — универсальные транспорты и журнал

HTTP/WS Client поддерживает TCP/TLS, mTLS client identity с точным origin
и проверенный Unix peer. Server поддерживает default same-UID и явно
настроенный групповой доступ. Приложения используют один сетевой слой
QXSLib, а не собственные реализации IPC. Journal имеет собственную схему
с атомарной metadata и отдельным NOT_SENT. Старые journal DB не меняются
автоматически. См. [docs/transport-v2.md](docs/transport-v2.md).

Целевая полная CTest matrix: Debug/Release/ASan 39, TSan 37; дополнительно
isolation, external consumers, invalid configs, umask, stress, final.
Результат приёмки определяется реальным запуском `scripts/acceptance.py`,
а не количеством зарегистрированных тестов.
