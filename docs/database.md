# Инфраструктура хранения данных QXSLib

## 1. Назначение

Модуль предоставляет технические механизмы работы с PostgreSQL и SQLite
для приложений QUAXIS. Не является ORM, сервером БД, самостоятельным
демоном, сервисом логирования или универсальной схемой бизнес-данных.

| Target | Заголовок | Зависимости |
|---|---|---|
| QXS::db | qxs/db/db.hpp | Core, Threads, OpenSSL Crypto (SHA-256 миграций) |
| QXS::postgres | qxs/db/postgres.hpp | QXS::db, libpq >= 14 |
| QXS::sqlite | qxs/db/sqlite.hpp | QXS::db, SQLite >= 3.37 |
| QXS::journal | qxs/db/journal.hpp | QXS::sqlite |

PostgreSQL не требует SQLite, SQLite не требует PostgreSQL. Ни один
backend не требует Net, HTTP, WebSocket, Server, JSON, Config, Log, Boost
или curl. libpq-fe.h и sqlite3.h — детали реализации, не public API.

## 2. Выбор библиотек

Изучены официальные libpq connection control, command execution,
asynchronous execution, single-row mode, transaction status и thread
safety. libpqxx даёт высокоуровневые C++ transactions, prepared statements,
streaming и RAII. Для QXSLib выбран libpq: непосредственно управляем
PQconnectPoll, PQsendQueryParams, PQflush, PQconsumeInput, PQisBusy,
PQgetResult и остановкой обмена при истечении абсолютного дедлайна.
Не строим вторую ORM и не добавляем исключения libpqxx к общей модели ошибок.

SQLite использует sqlite3_open_v2, sqlite3_prepare_v3, sqlite3_bind_*64,
sqlite3_step, sqlite3_finalize, sqlite3_progress_handler, busy handler,
authorizer, sqlite3_get_autocommit и extended result codes.

Официальная документация:

- https://www.postgresql.org/docs/18/libpq-connect.html
- https://www.postgresql.org/docs/18/libpq-exec.html
- https://www.postgresql.org/docs/18/libpq-async.html
- https://www.postgresql.org/docs/18/libpq-single-row-mode.html
- https://www.postgresql.org/docs/18/libpq-status.html
- https://www.postgresql.org/docs/18/libpq-threading.html
- https://www.postgresql.org/docs/18/sql-discard.html
- https://libpqxx.readthedocs.io/stable/prepared.html
- https://libpqxx.readthedocs.io/stable/thread-safety.html
- https://libpqxx.readthedocs.io/stable/performance.html
- https://sqlite.org/c3ref/open.html
- https://sqlite.org/c3ref/prepare.html
- https://sqlite.org/c3ref/step.html
- https://sqlite.org/c3ref/set_authorizer.html
- https://sqlite.org/c3ref/progress_handler.html
- https://sqlite.org/c3ref/c_dbconfig_defensive.html
- https://sqlite.org/pragma.html
- https://sqlite.org/rescode.html

## 3. Модель выполнения

Методы Session, Transaction, Pool::acquire, migrate и Journal —
синхронные с точки зрения вызывающего кода. PostgreSQL выполняет
неблокирующий сетевой обмен через libpq и poll, но worker ожидает его
завершения. SQLite выполняет SQL в вызывающем потоке.

Не вызывать эти методы на Asio I/O strand и не блокировать callback
Server/WebSocket Client. Выделить приложению ограниченный worker pool,
передать ему задачу, получить exclusive lease, выполнить unit-of-work,
передать HTTP Reply или другой completion обратно приложению. QXSLib
не создаёт неограниченные потоки и очереди. Отдельная эксплуатационная
инфраструктура workers/scheduler относится к этапу 11.

Pool потокобезопасен. Session и Transaction — move-only, exclusive.
Не использовать один и тот же handle конкурентно даже для двух SELECT.
Передача во владение другого потока допустима после завершения текущего
вызова и с внешней синхронизацией. Transaction сохраняет shared ownership
внутреннего lease, но это не означает разрешение конкурентных вызовов.

## 4. Ошибки, результаты и неопределённые операции

`Outcome<T> = std::expected<T, Failure>`. Ошибка хранит `std::error_code`,
SQLite native extended code либо PostgreSQL SQLSTATE (5 символов) и
`possibly_applied`. Строки SQL, значения параметров, пароль и сообщения
серверов не копируются в ошибку и не журналируются автоматически.

| Категория | Смысл |
|---|---|
| invalid_argument | Нарушен контракт входных данных/настроек |
| limit | Превышены ограничения SQL/параметров/результата |
| canceled / timeout | Отмена или локальный абсолютный дедлайн |
| connect / connection_lost | Не удалось установить/сохранить соединение |
| sql | Ошибка SQL, не выделенная отдельной категорией |
| constraint | SQLSTATE class 23 / SQLITE_CONSTRAINT |
| busy | Lock conflict, SQLite BUSY/LOCKED, PG 55P03 |
| serialization | PostgreSQL class 40, кроме 40003 |
| transaction_state | Недопустимое состояние владения транзакцией |
| pool_closed / pool_full | Закрытый пул либо заполнена очередь ожидающих |
| migration_mismatch | История миграций не совпадает с приложением |
| journal_conflict | Конфликт fingerprint или повреждённая форма записи |
| internal | Ошибка инфраструктуры, в том числе исключение |

PG SQLSTATE 57014 означает server query canceled (в том числе
statement_timeout). Локальное истечение deadline обозначается timeout.
40003, class 08, потеря соединения после отправки, исчерпание результата
после отправки и неизвестный COMMIT не считаются доказанным rollback.

`possibly_applied=true` — консервативное предупреждение, а не утверждение
об исполнении. В частности, ошибка лимита при INSERT ... RETURNING может
произойти после изменения БД. Ошибка SQLite при выполнении пишущей
команды также консервативно помечается. Не повторять её автоматически.
В рамках explicit transaction ошибочный statement делает transaction
непригодной к commit; rollback допустим. Отдельные эффекты доверенных
SQL-функций, sequences и внешних систем могут не подчиняться rollback.

После потери PG connection или локального прерывания обмена handle
закрывается (PQfinish), а не возвращается в пул. Открытая транзакция
будет завершена сервером согласно его состоянию; отправленная команда
может успеть выполниться. Локальный close не является подтверждением
серверной отмены. При наличии идентификатора операции выполнять
reconciliation по актуальному состоянию БД/внешнего API.

## 5. Дедлайны и отмена

`Control` содержит абсолютное значение steady_clock и std::stop_token.
По умолчанию срок 30 секунд от создания Control. Для последовательных
операций unit-of-work нужно передавать один и тот же Control:

```cpp
using namespace std::chrono_literals;
qxs::db::Control control{
    qxs::db::Control::Clock::now() + 5s,
    stop_source.get_token()
};
// pool.acquire(control) -> begin(control) -> execute(...,control)
// -> commit(control). Весь путь использует один абсолютный deadline.
```

PG poll проверяет отмену с периодом не более 25 мс в ожидании fd.
libpq connection используется в nonblocking режиме. Для TCP требуется
готовый hostaddr; это исключает обычный DNS lookup имени destination,
но libpq, TLS и ОС всё равно могут выполнять локальные блокирующие
операции, например чтение ключей/конфигурации. Не обещаем hard realtime.

SQLite progress handler проверяет deadline/stop в VM, busy handler
ожидает lock короткими интервалами. Системный fsync, блокирующий VFS и
выполнение отдельных SQLite функций не прерываются гарантированно.
Успешный завершившийся statement не преобразуется в cancel только из-за
запоздалого stop. Транспортный PG timeout после dispatch закрывает handle.

## 6. PostgreSQL

```cpp
#include <qxs/db/postgres.hpp>

qxs::db::PostgresOptions options;
options.host = "/run/user/1000/my-service/postgres"; // пример, доверенный путь
options.port = 5432;
options.database = "application";
options.user = "application_writer";
auto connection = qxs::db::connect_postgres(options);
```

Фактические каталог сокета, база, роль и порт задаются приложением.
Unix authentication определяется pg_hba.conf и правами каталога. Не
изменяем pg_hba.conf, не создаём роли, не запускаем/останавливаем
пользовательский PostgreSQL. TCP разрешён только с verify-full, одним
numeric hostaddr, identity host, абсолютным CA-файлом и TLS >=1.2.
GSS encryption отключено; не допускаем plaintext TCP fallback. Проверка
identity использует официальный libpq verify-full; это не custom TLS/SAN
профиль QXS::net, CN fallback зависит от поведения libpq/сертификата.

```cpp
options.host = "db.internal.example";
options.hostaddr = "192.0.2.10"; // пример: заменить реальным доверенным IP
options.ca_file = "/secure/config/ca.pem";
// password загружается приложением безопасным способом; не hardcode.
```

Настройки из доверенной конфигурации, не из HTTP запроса. Подстановка
conninfo/URI через dbname отключена (expand_dbname=0). Один host, без
multi-host или SSRF resolver. Для Unix запрещён непустой PGHOSTADDR;
PGSERVICE отвергается, прочие настройки окружения/файлы libpq считаются
доверенными. Процесс не должен конкурентно изменять environment.
Приложение отвечает за хранение secret, отсутствие core dumps и
использование least-privilege roles. std::string password не является
secure memory. Libpq может читать .pgpass и клиентские сертификаты.

На старте устанавливаются UTC, client_encoding=UTF8, bytea_output=hex,
search_path=public (pg_catalog ищется неявно), synchronous_commit=on,
statement_timeout (default 30s), idle_in_transaction_session_timeout=60s.
Уважайте серверные настройки и trusted schema. Успешный COMMIT не
обещает репликацию/резервное копирование; долговечность также зависит от
PostgreSQL fsync, storage, replication и административной конфигурации.

PostgreSQL выполняет одно parameterized statement через extended query
protocol (PQsendQueryParams). Это одноразовая подготовка/исполнение
unnamed statement; именованный persistent prepared cache, pipeline,
COPY, cursors и streaming-to-consumer API не предоставляются. Не нужно
добавлять второй SQL parser или ORM. Bulk insert можно выполнять одним
параметризованным многорядным SQL в пределах Limits и server limits.

## 7. SQLite

```cpp
#include <qxs/db/sqlite.hpp>

// Каталог заранее создаёт приложение, например install -d -m 0700 ...
qxs::db::SqliteOptions options;
options.path = "/home/application/.local/share/application/state.db";
auto connection = qxs::db::open_sqlite(options);
```

Только абсолютный доверенный путь или :memory:. Файловая БД — в каталоге
effective UID с mode 0700; существующие main/WAL/SHM/journal должны быть
обычными файлами того же UID, nlink=1, без group/other write. Каталог
самостоятельно не создаём. Используем NOFOLLOW и lstat, не меняем umask.
SQLite может создавать файлы с разрешениями, определёнными SQLite/umask;
конфиденциальность обеспечивается приватным каталогом. Доверенные
родительские компоненты пути, отсутствие bind-mount/symlink-подмен со
стороны того же UID — ответственность приложения. Это не защищённый
от самого владельца файлов sandbox. Не открываем существующую SQLite DB
дополнительным fd ради fstat: закрытие fd может снять process POSIX locks.

SQLITE_OPEN_READWRITE, FULLMUTEX, NOFOLLOW, опциональный CREATE. Проверка
sqlite3_db_readonly. Устанавливаются и проверяются WAL (для :memory:
ожидается memory), synchronous=FULL, foreign_keys=ON. Дополнительно
trusted_schema=OFF, defensive=ON, DQS=OFF, extension loading=OFF.
Authorizer запрещает прямые transaction/savepoint commands, ATTACH,
DETACH, PRAGMA, temporary/virtual tables. Это защита контракта, а не
песочница для SQL недоверенного пользователя. Использовать только
доверенный SQL; запросы параметризованы. WAL рассчитан на локальную
файловую систему с корректным locking; не использовать WAL на NFS.
В SQLite одновременно один writer. BEGIN IMMEDIATE позволяет заранее
получить writer lock; конкурирующие операции ограничены Control.

FULL не означает гарантии сохранности при неисправном оборудовании,
отключённом write barrier, лживом fsync или потере самого диска.
`:memory:` не переживает restart; пул нескольких :memory: соединений
создаёт независимые БД. Для :memory: обычно один Session или pool size=1.

## 8. Запросы и данные

```cpp
using namespace qxs::db;
// SQLite
Parameters values{std::int64_t{42}, std::string("текст с кавычкой '")};
auto r = session.execute("INSERT INTO item(id,name) VALUES(?1,?2)", values);
// PostgreSQL: VALUES($1,$2)
```

| Value | SQLite binding/result | PostgreSQL binding/result |
|---|---|---|
| nullptr | NULL | NULL, тип выводится из контекста/cast |
| int64_t | INTEGER | int8 parameter, результат — точный текст |
| double | REAL | float8 parameter, результат — текст |
| string | TEXT (точные байты, допускает NUL) | text-format parameter inferred type, NUL запрещён |
| Blob | BLOB (включая пустой) | binary bytea parameter, bytea result decoded из hex |

Не преобразуем NUMERIC, DECIMAL или BIGINT PostgreSQL автоматически в
binary floating point. SQLite type affinity определяется схемой, для
финансового учёта используйте INTEGER ticks либо строго валидированный
текст, не REAL. Типы Decimal/Money появятся на этапе 10. PostgreSQL
домены и прочие типы возвращаются текстом; bytea определяется по OID 17.
NULL отличен от пустого текста и пустого blob. Выражения SQLite могут
иметь специальную семантику при embedded NUL; передавайте binary как BLOB.
Параметры SQLite должны соответствовать количеству bind slots (лучше
?1,?2,... без пропусков), PostgreSQL — $1,$2,... с нужными cast. Нельзя
параметризовать SQL identifiers; не строить имя таблицы из внешнего ввода.

Один вызов — один statement. PostgreSQL запрещает несколько statements
в extended query. SQLite дополнительно проверяет tail после prepare;
разрешены пробельные символы, но не второй SQL и не trailing comments.
PG transaction-control SQL должен выполняться исключительно API
Transaction; попытка обхода обнаруживается по command tag/status после
dispatch и может уже иметь эффекты. Не считать это SQL security sandbox.
Не использовать session-local SET, PREPARE, LISTEN, advisory session locks
или другие эффекты в pooled SQL, кроме контролируемых действий:
DISCARD ALL при следующем checkout сбрасывает session-local состояние,
но не откатывает уже подтверждённые изменения и внешние эффекты SQL.

Rows содержит column names, owning rows и optional affected. PG affected
из PQcmdTuples (иногда содержит count SELECT/RETURNING); SQLite — delta
sqlite3_total_changes64, включая изменения триггерами, а не старое
значение sqlite3_changes от предыдущего запроса. Не использовать этот
счётчик для межbackend равенства семантики или права отправки операции;
Journal использует RETURNING и COMMIT. `command` — PostgreSQL command tag.

## 9. Ограничения ресурсов

| Limits | Default | Hard maximum |
|---|---:|---:|
| sql_bytes | 1 MiB | 16 MiB |
| parameters | 1024 | 32766 |
| parameter_bytes | 4 MiB | 64 MiB |
| rows | 10000 | 1000000 |
| columns | 256 | 2000 |
| result_bytes | 16 MiB | 256 MiB |

Все limits должны быть положительными. SQLite также применяет length,
SQL length, variable limits к native handle. PostgreSQL single-row mode
не копит весь PGresult; мы учитываем размер каждой строки, названий
колонок, Value и payload перед копированием. Внутреннее выделение libpq
для одной большой строки может превышать предел; SQLite engine может
использовать временные структуры, page cache и native allocations.
Ни result_bytes, ни сумма limits не являются жёстким RSS лимитом.
Использовать bounded SQL и server-side LIMIT, не запрашивать все тики.
Result ownership у вызывающего кода; если он копит результаты, QXSLib
не может ограничить его память.

## 10. RAII-транзакции

```cpp
using namespace qxs::db;
auto tx = session.begin(control, {.isolation=Isolation::serializable}); // PG
if (!tx) { /* обработка ошибки */ }
else {
    auto written = tx->execute("UPDATE item SET value=$1 WHERE id=$2",
                               {std::int64_t{5}, std::int64_t{42}}, control);
    if (written) {
        auto committed = tx->commit(control);
        // Проверить committed, including possibly_applied. Не retry вслепую.
    }
    // Если commit не состоялся: destructor best-effort rollback.
}
```

PG: default_level=READ COMMITTED, repeatable_read и serializable,
read_only/read_write. SQLite: default_level, deferred или immediate;
read_only профиль через sqlite3_stmt_readonly + authorizer (не security
sandbox, SQL доверенный). `sqlite_immediate` с PG либо read_only SQLite
отклоняется, неподдерживаемый isolation SQLite отклоняется.

Session::begin создаёт один активный Transaction. Session::execute и
повторный begin запрещены до завершения. Любая ошибка Transaction::execute
делает commit недопустимым. Для PG проверяется PQtransactionStatus и
command tag COMMIT, потому что aborted transaction может ответить ROLLBACK.
SQLite проверяет sqlite3_get_autocommit, поскольку отдельные ошибки могут
автоматически завершить транзакцию. Ошибка commit закрывает native handle,
не предпринимается повтор COMMIT. После commit/rollback transaction
теряет ownership. При отказе commit из-за failed state вызывайте rollback.
Destructor пытается сделать rollback с отдельным дедлайном 2 секунды,
при невозможности закрывает handle. Он не подтверждает rollback удалённой
системе, не бросает исключений, может ждать системные операции. Явный
rollback предпочтителен, если приложение должно получить его результат.
Вложенные транзакции/savepoints не входят в этот профиль: это решение
для явной единицы работы; не маскируем их обычным nested begin.

## 11. Connection pool

```cpp
using namespace qxs::db;
auto pool = Pool::create({.connections=4,.waiters=32},
    [options](Control c) { return connect_postgres(options,c); });
// Проверить pool, затем (*pool)->acquire(control).
```

Lazy factory создаёт соединение вне mutex. Включает connect/reset в
admission. Factory потокобезопасен, возвращает новый idle Session и
соблюдает Control; конфигурация неизменяема, её secrets не логируются.
Connections: default4, max1024; waiters: default64, max65536 (0 означает
немедленный отказ при заполнении). Нет гарантии FIFO/fairness. Успешный
acquire выдаёт exclusive move-only Session; Transaction может продлить
владение lease после уничтожения Session. Не возвращаем открытые/failed/
poisoned соединения в idle. PG при следующем checkout выполняет DISCARD ALL
вне транзакции; если reset не удался, соединение уничтожается и ошибка
возвращается без слепого retry. SQLite запрещает session-local SQL через
authorizer и не сбрасывает data/schema. Отложенная проверка живости PG
происходит при checkout и запросе; idle timeout/reaper не реализованы.

Pool::close останавливает admission и освобождает idle; уже выданные
lease и незавершённые factories не прерываются. wait_closed(Control)
ожидает освобождения всех учтённых handles; нельзя ожидать drain, удерживая
lease того же pool. Не разрушать объект Pool параллельно с вызовом его
метода. State может жить дольше Pool ради безопасного release.
Statistics показывает total, idle, leased (включая opening/reset),
waiting, closed. При close между удалением idle и списанием закрытых
handles total может включать закрываемые handles. Не гарантируется
моментальный серверный cleanup после PQfinish. Limit — на клиентские
handles, не количество remote processes на сервере.

## 12. Миграции

```cpp
std::vector<qxs::db::Migration> migrations{
    {1, {"CREATE TABLE item(id BIGINT PRIMARY KEY, value TEXT NOT NULL)"}},
    {2, {"ALTER TABLE item ADD COLUMN updated_ms BIGINT"}}
};
auto applied = qxs::db::migrate(session, "example.items", migrations, control);
```

Механизм opt-in. Приложение определяет SQL каждого backend и весь список
версий от 1 до N. Версии непрерывны, максимум 10000, 1..1024 statements
на миграцию, суммарный SQL <=64 MiB. SHA-256 по version, количеству и
length-prefixed bytes каждого statement (uint64 big endian).
Смена пробела в историческом SQL тоже является mismatch. Храним scope,
version, checksum, applied_ms (UTC epoch milliseconds) в
public.qxs_schema_migration (PG) либо main.qxs_schema_migration (SQLite).
Scope: 1..128 ASCII alnum, '.', '_', '-'. Таблица/схема opt-in, migration
роль должна иметь право CREATE и нужные DDL/DML. Если приложению нужна
другая схема metadata, оно может использовать собственный механизм.

PG transaction-scoped advisory lock на согласованном фиксированном ключе,
внутри READ COMMITTED; SQLite BEGIN IMMEDIATE. Проверяем всю существующую
историю как prefix перед изменением schema. Pending migrations и metadata
в одной transaction, откат при ошибке. Не применяем downgrade, пропуски,
изменённые версии, команды требующие nontransactional execution. Нет
автоматического rollback migration до прежней схемы. Не выполнять из
migration внешние побочные эффекты или SQL transaction control. Миграции
не выполняются автоматически при connect и не навязываются всем сервисам.
При неизвестном commit следующая проверка checksum/history помогает
reconciliation. Не изменять metadata вручную и не использовать scope
одного приложения для другого.

## 13. Устойчивый журнал операций

Журнал предназначен не для всех логов и рыночных тиков, а для операций,
которые нельзя безусловно повторить после потери ответа. В Gateway
пример — отправка запроса на размещение/отмену ордера. Библиотека не
содержит биржевых API и бизнес-стратегий.

`Journal::initialize` применяет opt-in migration SQLite scope
`qxslib.operation_journal`. Файловая SQLite обязательна; :memory:
отклоняется. Таблица main.qxs_operation_journal STRICT, id PRIMARY KEY,
fingerprint SHA-256 hex (64 lowercase), state, created_ms, updated_ms,
index(state,id). ID: 1..128 ASCII alnum, '.', '_', '-', ':'. Fingerprint
считает приложение по своей канонической операции, включая destination и
необходимые для уникальности идентификаторы; не сохранять исходный
секретный payload. Hash не шифрование, не защита слабых секретов от перебора.

```text
reserved --- CAS, durable commit ---> uncertain --- evidence ---> confirmed
    |                                  |
    +--- known not sent ---> rejected  +--- definitive evidence ---> rejected
```

1. reserve(id,fingerprint) атомарно вставляет запись либо возвращает
   существующую, если fingerprint совпадает. Несовпадение — conflict.
2. До внешней отправки выполнить transition(reserved,uncertain). Только
   `Outcome<bool>` с true после успешного COMMIT даёт право начать
   отправку. false, ошибка или неизвестный commit НЕ дают такого права.
3. Передать операцию внешней системе один раз, с её client order ID или
   другим прикладным idempotency key (если протокол его поддерживает).
4. После достоверного внешнего подтверждения выполнить
   uncertain -> confirmed/rejected. Не считать socket write подтверждением.
5. После restart читать uncertain(after_id,count) страницами и
   reconciliate через надёжные API; не отправлять повтор автоматически.

Если процесс погиб между durable uncertain и фактической отправкой,
операция останется uncertain, даже если на самом деле ничего не было
отправлено. Это сознательный консервативный выбор: отсутствие ответа
не означает отсутствие операции. Прикладной reconciliation разрешает
неопределённость. Exactly-once удалённой системы не гарантируется.
Concurrent producers / процессы конкурируют за один CAS; возвращённый
true относится только к победившему переходу. Переходы terminal назад
запрещены. reserve повторно не выдаёт право отправки. Отказ до отправки
можно зафиксировать reserved -> rejected. Не удаляем unresolved записи,
не делаем автоматическое удаление terminal; retention/архивация — политика
приложения. Временная метка wall clock UTC ms, updated_ms не убывает
за счёт max(previous,new), не используется как право отправки.

## 14. Тестирование

- qxslib.postgres_wire: scripted local peer, startup deadline/cancel,
  настоящий libpq protocol, single-row, SQLSTATE, bytea, lost COMMIT.
  Не является тестом настоящего PostgreSQL SQL engine.
- qxslib.postgres_real: временный локальный PostgreSQL cluster с отдельным
  private Unix socket, TLS на loopback, SCRAM password; параметризация,
  точные NUMERIC/BIGINT, constraints, transactions, migrations/advisory lock,
  isolation/read-only, DISCARD ALL, timeout, deferred COMMIT error,
  verify-full/wrong name/missing CA. Не использует уже существующую БД.
  Требует initdb/pg_ctl/postgres и непривилегированного пользователя.
  Skip code 77 при отсутствии server binaries или root. Для принятия этапа
  требуется реальный successful test, а не skipped.
- qxslib.sqlite: настоящий SQLite, binding, injection payload, NULL/empty,
  limits, cancellation, FK, rollback, migration checksum/atomicity,
  concurrent pool, waiters, close while factory, safe path, busy deadline.
- qxslib.journal: настоящая файловая SQLite, race на CAS, повторное
  открытие, conflict, page, crash fixture (отдельный процесс _exit).
  Не симулирует power-loss или отказ накопителя.

Проверить также isolated consumer для каждого backend и journal, Debug,
Release, ASan/UBSan, TSan, разные umask и repeat until-fail.
