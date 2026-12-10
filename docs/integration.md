# Этап 12 — интеграция QXSLib и приёмка

## Назначение

QXSLib остаётся набором независимых статических C++23 библиотек. Пример
`qxslib_example_service` — проверяемая композиция публичных интерфейсов,
а не production trading service и не замена QXSGateway. Не переносим
бизнес-логику бирж, схемы пользовательского учёта или торговые стратегии
в универсальные модули. Пример слушает исключительно IPv4 loopback.

Вся приёмка выполняется без реальных API-ключей, без ордеров и без доступа
к рабочим БД QUAXIS. Для запуска используется обычный пользователь Linux.

## Сборочные targets

- `qxslib_example_support`: внутренняя OBJECT library с общим service.cpp;
  не является новым публичным архивом QXS:: и не добавляет зависимостей
  существующим библиотекам.
- `qxslib_example_service`: полноценный launcher с CLI11, Config, Secrets,
  Log, Signals, Runtime, HTTP/WS Server, DB и Journal.
- `qxslib_service_driver`: тестовый launcher того же service.cpp без
  JSON/CLI/Log, чтобы проверять основной контур в TSan без JSON.
- `qxslib_service_client`: настоящие QXS HTTP/WS clients, Crypto, Encoding,
  Math и Process. Использует точную trusted_origin для loopback.

В полной standalone test configuration автоматически добавляются:

| CTest | Контур |
|---|---|
| `qxslib.integration_sqlite` | driver + SQLite ledger + SQLite journal + Python peer + QXS clients |
| `qxslib.integration_pg` | driver + настоящий Unix PostgreSQL ledger + SQLite journal + Python peer + QXS clients |
| `qxslib.integration_example` | CLI/config/secrets/log launcher + SQLite ledger + оба клиента |

Третий тест не регистрируется при отключённом JSON/Config. Все три
проверки используют один service.cpp, не заменяют его тестовой реализацией.
Для внешнего потребителя можно явно включить `QXSLIB_BUILD_EXAMPLES=ON`.
Опция по умолчанию OFF и не затрагивает прежние изолированные consumers.

## Архитектура и владение

1. CLI разбирает только аргументы запуска, `--check-config` проверяет JSON
   schema, диапазоны, пути и приватный key file; не открывает БД и listener.
2. Signals блокирует SIGINT/SIGTERM до создания threads. Log создаётся позже.
3. Runtime регистрирует storage hook, затем listener hook. Миграции
   выполняются явно при старте. PostgreSQL использует только Unix socket
   доверенной конфигурации, без DSN из пользовательского HTTP запроса.
4. Асинхронный Server использует отдельный Asio io_context и поток. HTTP
   handler проверяет readiness, маршрут, HMAC, затем передаёт владеющие
   Request/Reply в ограниченный Worker Pool. DB запросов на strand нет.
5. Worker передаёт один абсолютный deadline и stop_token в DB Control.
   Все операции получают lease в одном порядке: сначала journal, затем
   ledger. Никакого ожидания future на сетевом executor.
6. Scheduler выполняет периодический DB probe через worker pool. Health
   snapshot отражает TTL; `/readyz` не делает сетевых или DB запросов.
7. SIGTERM: Runtime снимает readiness, останавливает Scheduler, вызывает
   listener quiesce, закрывает приём новых задач, ждёт workers, дренирует
   сетевые callbacks и только потом освобождает storage. Срок drain
   ограничен; hard kill произвольной C++ функции не гарантируется.
8. Log shutdown идёт после завершения Runtime, Signals освобождается
   последним в main. При ошибке старта hooks очищаются в обратном порядке.

## Синтетический протокол примера

Операции **не являются ордерами**. DEMO и UNIT — тестовые идентификаторы
активов. Тело POST /record содержит три ASCII строки без завершающего LF:

```
alpha
0.005
60000.05
```

Сумма = количество DEMO × цена в UNIT. Decimal/Money округляет один раз
до 8 знаков half_even, форматирует фиксированный scale. Результат выше —
`300.00025000`. SQLite хранит его как TEXT, PostgreSQL — NUMERIC.

Для обоих POST используется HMAC-SHA256 от точных байтов
`target + LF + body` в заголовке `X-QXS-Signature` (64 hex). Секрет —
ровно 32 случайных байта, читается `read_secret_file` из приватного файла.
SQL параметризован, id содержит только буквы, цифры, `_` и `-`.

| Endpoint | Поведение |
|---|---|
| GET /livez | 200 если live, иначе 503 |
| GET /readyz | 200 если ready, иначе 503 |
| GET /metrics | Prometheus text 0.0.4 |
| POST /record | 201 новая запись; 200 подтверждённая неизменная; 409 конфликт/uncertain; 403 неверный MAC |
| POST /reconcile | тело = id; 200 только при наличии совпадающего ledger evidence |
| WS /events | только loopback, Origin запрещён; синтетическое welcome `ready`, echo |

Не копировать этот протокол в публичный Gateway: HMAC не скрывает тело,
не содержит timestamp/nonce и не обеспечивает общую защиту от replay;
write idempotency привязана к уникальному id и fingerprint точных байтов.
GET/WS endpoints не аутентифицируют локальных пользователей, никаких
конфиденциальных данных через них не передаётся. Реальный Gateway требует
TLS/mTLS или Unix peer policy, прикладную авторизацию и свой API contract.

## Надёжность записи

Два независимых хранилища не образуют распределённую транзакцию. Порядок:

- Journal reserve с SHA-256 тела; конфликт payload по тому же id отклоняется.
- Захват ledger lease; атомарный переход reserved -> uncertain в journal.
- Только успешный journal commit и выигранный CAS разрешают ledger INSERT.
- Ledger transaction commit; запись имеет PRIMARY KEY id и fingerprint.
- CAS uncertain -> confirmed в journal. Ошибка этого шага не означает,
  что ledger не был записан. Не выполняем автоматический retry.
- Повтор confirmed проверяет evidence и сумму в ledger; если хранилища
  восстановлены несогласованно, возвращает конфликт, а не новую запись.
- Reconciliation не пишет ledger. Если имеется подтверждённая запись с
  совпадающими id и fingerprint, допускает uncertain -> confirmed. При
  отсутствии записи сохраняет uncertain. Для реальной биржи вместо
  ledger требуется документированное доказательство исполнения у провайдера.

Python fixture запускает процесс дважды. Между запусками целенаправленно
изменяет **только временную тестовую SQLite journal** на uncertain после
успешной записи ledger. Дополнительно создаёт uncertain без ledger evidence.
Это моделирование конкретного recovery window, а не физическое отключение
питания. Тест проверяет отсутствие повторной записи и точные суммы после
restart; физический crash тест журнала отдельно существует с этапа 9.

## Локальный ручной запуск примера

После полной успешной сборки:

```bash
cd /home/quaxis/Development/repos/quaxistech/QXSLib
umask 077
D=$(mktemp -d /tmp/qxs-example-XXXXXX)
export D
python3 - <<'PY'
import json, os, pathlib, secrets
p = pathlib.Path(os.environ['D'])
(p / 'secret').write_bytes(secrets.token_bytes(32))
(p / 'config.json').write_text(json.dumps({
    'port': 0, 'ledger_path': str(p / 'ledger.db'),
    'journal_path': str(p / 'journal.db'), 'key_file': str(p / 'secret')
}))
PY
./build/acceptance/debug/qxslib_example_service --config "$D/config.json" --check-config
./build/acceptance/debug/qxslib_example_service --config "$D/config.json"
```

Сервис печатает `PORT <number>` после bind. Проверять `/readyz` до 200.
Остановка Ctrl+C или SIGTERM. Порт 0 выбирает ОС; не открывать listener
в Интернет. Для PostgreSQL в config установить ledger_path пустой строкой,
postgres_socket абсолютным каталогом, postgres_port, postgres_database,
postgres_user. Использовать отдельную тестовую БД. Никаких миграций
существующей рабочей БД в этом примере. Пример не предоставляет credentials
для чужих кластеров и не меняет pg_hba.conf пользователя.

## Единая приёмка на Ubuntu

Проверить зависимости:

```bash
cmake --version
g++ --version
ninja --version
python3 --version
pkg-config --modversion libcurl libpq sqlite3 openssl
pg_config --version
pg_config --bindir
ls -l "$(pg_config --bindir)"/{initdb,pg_ctl,postgres}
```

Требуются также ранее установленные Boost.JSON/URL/headers, spdlog >= 1.15.3,
CLI11 >= 2.4, libcurl >= 8.10, OpenSSL >= 3, libpq >= 14, SQLite >= 3.37.
Реальный PostgreSQL проверяется отдельным временным кластером. Если server
binaries отсутствуют — установить соответствующий PostgreSQL пакет, не
переинициализировать существующий кластер. Тесты не должны быть skipped.

Запуск **всей** матрицы одной командой после внесения и коммита исходников:

```bash
python3 scripts/acceptance.py --phase all --jobs 1
```

Независимые build directories: `build/acceptance/{debug,release,asan,tsan}`,
`only-*`, `external-*`, `invalid-*`. Логи и JUnit XML: `build/acceptance/logs/`.
Старые build/debug и build/release не перезаписываются. Команда не выполняет
`git add`, commit, push или редактирование исходников. `--fresh` сбрасывает
CMake cache выбранных конфигураций; по умолчанию используется incremental build.

| Фаза | Проверка |
|---|---|
| debug | 38 тестов, 23 статических архива |
| release | 38 тестов, 23 архива |
| asan | 38 тестов, AddressSanitizer + UndefinedBehaviorSanitizer + Werror |
| tsan | 36 тестов, 21 архив, JSON/Config отключены; E2E driver сохранён |
| isolation | 21 конфигурация / 87 тестов |
| external | 20 независимых consumers, включая полноценное приложение |
| invalid | 9 конкретных ожидаемых ошибок CMake |
| umask | 4 маски / 152 теста |
| stress | 1140 Release повторений, 550 ASan/TSan повторений |
| final | повторная сборка и 150 тестов четырёх основных profiles |

Числа относятся к зарегистрированным тестам и планируемым повторам, не к
результатам уже выполненной приёмки. Каждая команда проверяет return code;
CTest дополнительно проверяется по JUnit XML и ожидаемому количеству уникальных
тестов. `Skipped`, `Not Run`, ASan/UBSan/TSan reports — не успех. `-Werror`
активен во всех профилях, `-Wno-error=tsan` допускает только известную
диагностику компилятора atomic_thread_fence, не подавляет отчёты TSan.

После ошибки исправить исходники и повторить нужную фазу, например:

```bash
python3 scripts/acceptance.py --phase debug --jobs 1
python3 scripts/acceptance.py --phase asan --jobs 1
```

Вызов отдельной фазы сообщает PHASE PASSED, не общую готовность. После
исправлений сохранить коммит и снова выполнить `--phase all`. Полная
приёмка требует чистого дерева и неизменного HEAD от начала до конца.
Не использовать `--repeat until-pass`, не скрывать предупреждения и не
заменять настоящий PostgreSQL scripted wire fixture. Повторы и CMake
проверки продолжаются только пока предыдущий шаг успешен.

## Версионирование и внедрение в приложения

Текущая версия проекта остаётся 0.1.0 в корневом CMakeLists.txt. Не создаём
release tag до полной приёмки на целевой Ubuntu. После исправления всех
ошибок фиксируем точный принятый commit; только он может использоваться
как pin в приложениях. Не ссылаться на движущуюся ветку main в production.

Подключение в родительский проект: `add_subdirectory` с локальным checkout
конкретного commit либо CMake FetchContent с неизменяемым GIT_TAG (полный
40-символьный SHA). Репозиторий может требовать аутентификацию; ключи Git
не в CMakeLists.txt. Подключать только необходимые `QXS::` targets.
Пример проверенного подхода — tests/integration/all_consumer/CMakeLists.txt.
Остальные 19 consumers проверяют отсутствие ненужных dependencies.

### QXSGateway — первый потребитель

Сверен текущий main c1390ba34f9e0f354a81eb0da66bdcff2c13f205
(`Initialize QXSGateway C++23 project`). На нём CMake уже собирает gatewayd
из apps/gatewayd/main.cpp и dependency_test; Boost.JSON, CURL, OpenSSL,
SQLite и Threads ищутся напрямую. Не добавлять второй core/logger/HTTP
framework. В следующем этапе Gateway заменить общую инфраструктуру на
QXS::core, QXS::config, QXS::log, QXS::net, QXS::http, QXS::websocket,
QXS::server, QXS::sqlite, QXS::journal, QXS::decimal, QXS::money,
QXS::crypto, QXS::encoding, QXS::runtime, QXS::process и QXS::cli по
фактическим потребностям. Уникальные контракты Gateway остаются в Gateway.
Сохранить QXS_GATEWAY_VERSION как версию приложения, отдельно от QXSLib.
Сначала выполнить его существующие dependency/version tests, затем
интеграционные тесты ядра и только потом адаптер Bitget по актуальному SPEC.

### QUAXIS Rewards

Сверен main a8a6219cbdcca8f08097abb5ee39b1216594b5d6. Существуют
services/rewards/src/app/{bootstrap,scheduler,work_registry} и отдельные
DB stores, включая writer, budget_store, security_store и recovery_store.
QXSLib может предоставить общий transport, operation control и DB session,
но сохраняются единственный writer, PostgreSQL-only management, схема
миграций, budget ticks, безопасность и семантика SPEC Rewards. Не заменять
таблицы Rewards универсальным Journal и не переносить business state в
QXSLib. Интеграция только отдельным проверяемым изменением Rewards.

### InvestBot

Сверен main 8f7928ac45ff66eee3ae121e26fe612db9023d79. Имеются
src/http_client.*, app_config.*, operation_control.hpp, observation_scheduler.*,
service_health.hpp, service_keys.*, journal.*, state_store.* и provider_budget.*.
Кандидаты на замену: общий HTTP transport, config/secrets, управление задачами,
health, низкоуровневый journal/storage. Сначала сопоставить контракты и
тесты, исключить потерю retry/reconciliation semantics и точности бюджета.
Прикладные стратегии, фильтры, модель анализа и события остаются в InvestBot.

Ни один из этих трёх репозиториев не изменялся в этапе 12 QXSLib. Миграция
реальных приложений требует отдельной приёмки каждого приложения и его
SPEC; нельзя считать её проведённой по результатам демонстрационного сервиса.

## Официальные источники

- https://cmake.org/cmake/help/latest/manual/ctest.1.html
- https://cmake.org/cmake/help/latest/command/add_subdirectory.html
- https://cmake.org/cmake/help/latest/module/FetchContent.html
- https://docs.python.org/3/library/subprocess.html
- https://www.postgresql.org/docs/current/app-initdb.html
- https://www.postgresql.org/docs/current/app-pg-ctl.html
- https://www.rfc-editor.org/rfc/rfc6455
