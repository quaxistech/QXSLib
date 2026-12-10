# Эксплуатационные компоненты QXSLib

## 1. Границы ответственности и зависимости

Этап 11 вводит `QXS::concurrency`, `QXS::process`, `QXS::metrics`,
`QXS::health`, `QXS::cli`, `QXS::runtime`. Все опциональны при
`add_subdirectory()`. Самостоятельная сборка включает их по умолчанию.
Runtime требует явно включённых Concurrency, Metrics и Health. Process и CLI
независимы от Runtime; ни один компонент не требует DB, Net, JSON или Log.

Система ориентирована на Linux/glibc >= 2.34 и GCC с полноценным C++23.
CLI требует установленный CLI11 >= 2.4 с target `CLI11::CLI11`.
В production не скачиваем зависимости во время configure. Для Ubuntu:

```bash
dpkg-query -W libcli11-dev
```

При отсутствии пакета установи только `libcli11-dev`. Другие новые системные
пакеты не нужны. Сервисное окружение, конфигурация systemd, credentials,
роли БД, endpoint авторизация и бизнес-схемы остаются приложению.

## 2. Control: дедлайн и кооперативная отмена

`qxs::ops::Control` — лёгкое значение с `steady_clock::time_point` и
`std::stop_token`. По умолчанию deadline бесконечен (явная политика
вызывающего кода), кроме default argument `process::run` (30 секунд).
`ops::check(control)` отдаёт `operation_canceled` при запрошенном stop,
затем `timed_out` при достигнутом deadline. UTC не участвует в таймаутах.

Контроль не является сигналом операционной системы и не убивает потоки.
Блокирующий DB driver принимает собственный `qxs::db::Control` — передаём
тот же deadline и token, не рассчитывая новую продолжительность операции:

```cpp
// В приложении, которое выбрало QXS::concurrency и QXS::postgres:
auto ticket = workers.submit([pool](qxs::ops::Control c) -> qxs::Result<void>
{
    const qxs::db::Control db_control{c.deadline, c.stop};
    auto session = pool->acquire(db_control);
    if (!session) return std::unexpected(session.error().code);
    auto rows = session->execute("SELECT 1", {}, db_control);
    if (!rows) return std::unexpected(rows.error().code);
    return {};
});
```

Это пример проверки связи, не универсальная схема обработки DB ошибок.
При записи обязательно сохранять весь `db::Failure`, включая
`possibly_applied`, а не только `error.code`. Ни scheduler, ни worker pool
не должны автоматически повторять неясный COMMIT.

## 3. Worker Pool

### Публичный контракт

`Pool::create({workers, queue})` создаёт 1..64 рабочих потоков и очередь
1..65536 ожидающих задач. Значения по умолчанию: 4 и 256. Создание потоков
частично может не удаться — RAII закрывает уже созданные потоки. Не
изменяем глобальные executor, affinity или thread settings.

`submit(Task, Control)` принимает move-only callable с сигнатурой
`Result<void>(Control)`. Admission происходит под mutex; если очередь
заполнена, сразу получаем `no_buffer_space`, а не блокирующее ожидание.
Отказ после закрытия даёт `operation_canceled`. Deadline/stop проверяются
при admission и непосредственно перед вызовом. Callable выполняется только
на worker, но может успеть завершиться раньше возврата `submit()`.

Ticket — копируемое право отмены и наблюдения общей `shared_future`.
Уничтожение Ticket не отменяет задачу. `request_stop()` запрашивает отмену,
не гарантирует, что задача ещё не стартовала. Внешний token связан с локальным
stop-state через `stop_callback`; это позволяет отменять каждую задачу
независимо от токена приложения. Пример:

```cpp
using namespace std::chrono_literals;
auto pool = qxs::concurrency::Pool::create({2, 32});
if (!pool) return 1;
auto ticket = (*pool)->submit([](qxs::ops::Control c) -> qxs::Result<void>
{
    if (auto check = qxs::ops::check(c); !check) return check;
    // Ограниченная работа; дальше снова проверяем control.
    return {};
}, {qxs::ops::Control::Clock::now() + 5s, {}});
if (!ticket) return 2;
(*pool)->join();
const auto completion = ticket->future().get();
return completion.started && !completion.error ? 0 : 3;
```

### Completion и остановка

Completion содержит `started` и `error`:

- `started=false` — callable не вызывался; pending cancellation или deadline.
- `started=true` — callable действительно начал выполняться, но это не
  доказательство результата внешней операции. Ошибка из callable сохранена.
- Исключения callable преобразуются в `not_enough_memory` или `io_error`;
  произвольные `what()` не записываются автоматически.
- После выполнения не переписываем успех поздней отменой. Запуск задачи,
  deadline и внешние side effects нельзя свести к одному флагу cancellation.
- У ожидающей задачи индивидуальный stop не удаляет её из FIFO немедленно;
  она завершится при извлечении или cancel shutdown. Running task сама
  проверяет Control. Внутреннего watchdog, прерывающего callback, нет.

`shutdown(drain)` запрещает новые admission и обрабатывает принятые tasks.
`shutdown(cancel)` дополнительно запрашивает stop активных задач и извлекает
не начавшиеся задачи с canceled completion. Эскалация drain -> cancel
разрешена; обратного перехода нет. Stop callbacks исполняются синхронно,
поэтому вызовы `request_stop` происходят вне mutex очереди.

`wait_idle(Control)` ожидает, пока не останется pending/running callable;
при открытом admission это лишь моментальный критерий, а не гарантия
отсутствия следующих задач. `join()` закрывает admission и ждёт worker
threads. Он вызывается ровно одним управляющим потоком, после завершения
конкурентных shutdown calls. Нельзя join/wait_idle из задачи того же Pool
или ждать собственный future. Stop callbacks должны быть короткими,
не блокироваться на future и не выбрасывать исключения. Деструктор делает
cancel/join. Последний владелец Pool не должен уничтожать его на worker.

Callable должен владеть своими аргументами либо иметь доказанное время жизни
ссылок до join. Готовый future означает завершение callable, но не гарантирует,
что уже разрушены все его captures/stop registrations. Не создавать
циклическое владение Pool из его же pending задач. При stop/cancel
не обещаем hard timeout: чужой блокирующий syscall или callback может
задержать join. Принудительное завершение сервиса — внешняя политика.

Статистика: queued, running, accepted, rejected, completed, failed,
accepting. Счётчики насыщаются на UINT64_MAX; rejected относится к отказам
admission после формирования корректного Work, а не к invalid callable или
ошибке выделения памяти до admission. failed включает отмену и timeout.

## 4. Scheduler

Один timer thread на Scheduler, прикладные задачи выполняются исключительно
в переданном `shared_ptr<Pool>`. Планировщик проверяет готовые futures с
bounded polling (по умолчанию 10ms, диапазон 1ms..1s), не ждёт их блокирующе.
Регистрация ограничена 256 по умолчанию (1..65536). ScheduleId монотонен
в пределах экземпляра, не повторно используется; 0 не выдаётся.

`Schedule` задаёт first (steady clock, ±365 суток от текущего момента),
period (0 — one-shot, иначе <=24h), timeout (1ms..24h, включая очередь Pool)
и cadence. Пример:

```cpp
using namespace std::chrono_literals;
auto pool = qxs::concurrency::Pool::create({2, 64});
if (!pool) return 1;
auto scheduler = qxs::concurrency::Scheduler::create(*pool);
if (!scheduler) return 2;
auto id = (*scheduler)->add({qxs::concurrency::Clock::now(), 1s, 500ms,
    qxs::concurrency::Cadence::fixed_rate_skip},
    [](qxs::ops::Control c) { return qxs::ops::check(c); });
if (!id) return 3;
// ... управляющий поток приложения ...
if (!(*scheduler)->cancel(*id)) return 4;
(*scheduler)->join();
(*pool)->join();
```

Fixed delay — следующий запуск через period после наблюдаемого completion;
после отказа admission — через period после попытки. Fixed rate skip —
сетка исходного first, пропущенные интервалы не воспроизводятся. Если
предыдущая задача ещё не закончилась, новый экземпляр того же schedule не
принимается. При наблюдении completion просроченные ticks пропускаются,
даже если завершение фактически произошло немного раньше polling.

Один отказ admission не повторяется немедленно; periodic продолжится на
следующем сроке, one-shot удалится. One-shot ошибки наблюдаются через
прикладной callable/metrics, агрегатная статистика содержит rejected/failed.
`cancel(id)` необратимо удаляет регистрацию и запрашивает stop принятой
задачи. После cancel будущих admission по id не будет, но уже допущенный
callable может завершаться или стартовать в окне гонки до наблюдения stop.
Нет гарантии мгновенного завершения. Отменённые регистрации не входят в
running/completed Scheduler, которые отражают только отслеживаемые entries;
Pool продолжает учитывать все принятые tasks. Для точных результатов
отдельных прикладных операций используй Ticket или собственный outcome.

`shutdown()` удаляет все расписания, отменяет принятые jobs. `join()` ждёт
только scheduler thread. Pool следует остановить отдельно. Scheduler
удерживает pool; не допускать уничтожения последнего Pool owner внутри
worker. Scheduler destructor/join нельзя вызывать из его собственного
timer thread. Операции add/cancel/statistics потокобезопасны.

## 5. Process: Linux child processes

Используется `posix_spawn`, не `system()`, `popen()` или shell parser.
Request.executable — доверенный абсолютный путь (включая доверенные
symlinks). Arguments передаются отдельными strings, без shell expansion.
Environment — явный NAME=value список, по умолчанию пустой. Не наследуем
PATH, HOME, LD_PRELOAD и другие переменные автоматически. Явно переданные
arguments/environment остаются доверенными: библиотека не является sandbox.
Не помещать ключи/пароли в argv или env; используй credentials/files.

stdin открывается как `/dev/null`. Два CLOEXEC pipes перехватывают stdout
и stderr независимо. Parent read ends nonblocking; child write ends
blocking, чтобы не менять семантику обычной программы. `dup2` и
`posix_spawn_file_actions_addclosefrom_np` исключают передачу случайных
fd >=3. Для closefrom требуется glibc >=2.34. Child запускается с пустой
signal mask и default dispositions, отдельной process group (PGID=PID).
Это важно, когда parent использует Signals.

```cpp
qxs::process::Request request;
request.executable = "/usr/bin/true";
auto result = qxs::process::run(request);
if (!result) return 1; // spawn/validation error.
if (!result->success()) return 2; // наблюдённое завершение/отказ после spawn.
return 0;
```

По умолчанию stdout/stderr ограничены 1 MiB каждый, максимум 16 MiB каждый.
Суммарные argv/environment <=1 MiB (дополнительные системные ограничения
ARG_MAX всё равно действуют), <=1024 элементов на список, NUL запрещён.
Превышение capture limit сохраняет только разрешённый префикс, ставит
truncated и инициирует остановку. При выводе в журнал применять политику
редактирования и экранирования — output может содержать секреты и бинарные
данные. Лимит — на сохранённые bytes, не суммарный RSS процесса.

После успешного spawn результат содержит Reason и наблюдённый exit_code
либо signal. Отмена/timeout/output_limit/io_error запускают SIGTERM, после
terminate_grace (default 500ms, 0..30s) — SIGKILL process group. При нормальном
выходе leader drain продолжается до EOF либо exit_drain_grace (default
200ms). Если потомки удерживают pipes, возвращается inherited_pipe и
выполняется group cleanup. `waitid(WNOWAIT)` наблюдает exit, не освобождая
PID, до завершения group cleanup; затем waitpid собирает leader. После
SIGKILL ограничиваем drain даже если потомок вне группы удерживает pipe.
Процесс, закрывший stdout/stderr и ушедший из группы, не обязательно
будет остановлен. Нормальный exit leader с EOF не убивает background
children. Process group не cgroup, не process tree sandbox.

Приложение не должно устанавливать SIGCHLD=SIG_IGN, SA_NOCLDWAIT либо
конкурирующий generic waitpid(-1) reaper для этих детей. При ECHILD не
посылаем сигнал по уже потенциально переиспользованному PID. Спавн и kernel
reap могут блокироваться за пределами deadline (например, uninterruptible
sleep); API предназначен для worker thread, не сетевого strand. Poll interval
10ms — разрешение проверки stop, не real-time guarantee. Если exit и EOF
наблюдены до следующей проверки stop, сохраняем exit result.

## 6. Signals

Синхронно получаем SIGINT, SIGTERM, SIGHUP, SIGUSR1, SIGUSR2 через
Linux signalfd. Не устанавливаем глобальные async handlers и не вызываем
C++ allocator/mutex из обработчика POSIX сигнала. Один Signals на процесс,
создание, wait и close на одном управляющем потоке. Прежняя signal mask
сохраняется и восстанавливается. Требуются default dispositions выбранных
сигналов. Конкурентный сторонний signal consumer не допускается.

ВАЖНО: блокировать сигналы ДО создания threads (включая Asio, Runtime,
DB workers, Log). Существующие потоки не меняют mask автоматически.
Пример последовательности main():

```cpp
const std::array signals{qxs::process::Signal::interrupt,
                         qxs::process::Signal::terminate};
auto signal_source = qxs::process::Signals::create(signals);
if (!signal_source) return 1;
auto runtime = qxs::runtime::Runtime::create();
if (!runtime || !(*runtime)->start()) return 2;
auto event = (*signal_source)->wait();
auto stopped = (*runtime)->shutdown(qxs::concurrency::StopMode::drain,
    {qxs::ops::Control::Clock::now() + std::chrono::seconds(20), {}});
runtime->reset();
// При завершении процесса close восстановит исходную маску.
// Повторный pending SIGTERM может выполнить default action.
return event && stopped ? 0 : 3;
```

Стандартные сигналы могут объединяться (не очередь событий с гарантией
каждой доставки). Thread-directed сигнал должен быть направлен waiter
либо процессу, а не произвольному worker. После join всех threads можно
явно close; pending сигналы при восстановлении mask могут доставиться.
Неверный поток при close возвращает ошибку, деструктор при нарушении
thread-ownership вызывает terminate вместо молчаливого оставления маски.

## 7. Metrics: ограниченные счётчики и Prometheus

Registry хранит series в едином mutex-protected состоянии. Handle может
пережить Registry; данные освобождаются при уничтожении последнего handle.
Регистрация duplicate identical series возвращает существующий handle.
Имя family, help, kind, schema labels и buckets должны совпадать у всех
series одной family. Labels сортируются по имени, дубли запрещены.
Reserved suffix `_bucket`, `_sum`, `_count` запрещён в исходном имени,
чтобы не конфликтовать с histogram; counter требует `_total`.

```cpp
using namespace qxs::metrics;
auto registry = Registry::create({128, 1024 * 1024});
if (!registry) return 1;
auto requests = (*registry)->add({"gateway_requests_total", "Requests",
    Kind::counter, {{"method", "GET"}}, {}});
auto latency = (*registry)->add({"gateway_duration_microseconds", "Latency",
    Kind::histogram, {}, {100, 1000, 10000}});
if (!requests || !latency || !requests->increment() || !latency->observe(850)) return 2;
auto exposition = (*registry)->prometheus();
if (!exposition) return 3;
// Передать результат доверенному metrics endpoint как text/plain; version=0.0.4.
```

Counter uint64, Gauge int64, Histogram nonnegative uint64 observations,
uint64 count/sum и cumulative buckets. Ошибка переполнения не меняет
sample. Не скрываем saturation: значения не сбрасываются автоматически.
Histogram использует целые единицы имени (например microseconds, bytes),
не выдаёт их за секунды. `+Inf` count генерируется автоматически.

Bounds: 1..4096 series (default 256), 8 labels на series, имя <=96 ASCII,
label value <=128 ASCII, help <=256 ASCII, 1..32 строго возрастающих
buckets, exposition 1..64 MiB (default 16 MiB). Разрешены ASCII и newline
в help/values, backslash/quote/newline экранируются по формату Prometheus.
Не допускаются raw CR или control chars. Нет автоматических динамических
labels из query/URL/order ID/user ID. Не использовать secrets даже в labels.
Snapshot копирует согласованное состояние под mutex, сериализация вне него.
При превышении output cap — ошибка, не частичный scrape. Prometheus text
0.0.4 не гарантирует целочисленную точность в backend Prometheus (float64).
Никакой HTTP endpoint, push gateway, retention или внешнего telemetry
клиента здесь нет. Это транспортонезависимая instrumentation.

## 8. Health

Health registry не выполняет запросы к DB в момент HTTP scrape. Регистрируем
зависимости при startup, затем worker/probe обновляет enum status и safe
integer diagnostic. Capacity default 128, диапазон 1..4096, имя уникально,
TTL 1ms..24h либо явно nullopt (не устаревает автоматически). Возраст
монотонный. Идентификатор локален Registry; не смешивать ID экземпляров.
Unknown без observation имеет age=nullopt; stale означает, что последний
report существует, но TTL истёк. Raw status сохраняется отдельно от stale.

| Phase | live | ready |
|---|---|---|
| starting | true | false |
| running | по обязательным liveness dependencies | по обязательным readiness dependencies и live |
| stopping | true | false |
| stopped / failed | false | false |

Unknown, stale и unhealthy блокируют соответствующий scope только для
required dependency в running. Degraded означает «работает с ограничениями»
и не блокирует readiness автоматически; если обслуживать нельзя, публикуй
unhealthy. Optional dependency влияет на degraded, не блокирует готовность.
Если live=false, ready также false. Phase monotonic; terminal не возвращается
в running. Не давать произвольному клиенту обновлять health status.

HTTP mapping в приложении: /livez -> 200/503 по live, /readyz -> 200/503
по ready; подробные dependencies публиковать только доверенным операторам.
При ошибке snapshot fail closed (503). Не публиковать SQL, пароли, URL или
сырой exception.what. Успешный health scrape не доказывает финансовую
сверку, отсутствие backlog или отсутствие гонки после observation.

## 9. CLI11

`configure_service` регистрирует общие --config, --check-config, --version
и доверенное имя CLI::App. CLI11 оставляет приложению subcommands, flags,
validators, option dependencies. `parse` проверяет argc и суммарный объём,
использует официальный `App::parse(argc, argv)`, а для help/version —
`App::exit`. Сырой ParseError::what и аргументы не печатаются автоматически.
Пользовательские validator/callback/formatter сами должны не утекать секреты.
Парсинг не транзакционен: bound options использовать только при run=true.
`--check-config` является флагом; чтение/проверка файла и выход без запуска
сервиса — обязанность main приложения. CLI не создаёт Runtime автоматически.

```cpp
CLI::App app("Example service");
qxs::cli::ServiceOptions options;
if (!qxs::cli::configure_service(app, options, "example", "1.0")) return 1;
int workers = 4;
app.add_option("--workers", workers)->check(CLI::Range(1, 64));
auto parsed = qxs::cli::parse(app, argc, argv, std::cout, std::cerr);
if (!parsed.run) return parsed.exit_code;
// Далее загрузить и валидировать configuration. Если check_config,
// выйти до старта network, DB writes и worker pool.
```

## 10. Runtime и lifecycle

Runtime создаёт pool, scheduler, metrics и health, но не собственный Asio
io_context, DB, server, log или signal handler. До start регистрируются
Hook{name, start, quiesce, stop} в порядке зависимостей. start/stop обязательны,
quiesce опционален. Hook names уникальны, count default 64 (1..1024).
Состояние одноразовое, запуск после stop не допускается. Все lifecycle
методы и errors() принадлежат одному управляющему потоку.

Startup выполняет start hooks вперёд. Hook с частично выполненным start
также считается attempted. При ошибке/cancel/deadline выполняем reverse
quiesce и cleanup всех attempted hooks, включая failing hook; не стартуем
следующие. Rollback имеет собственный Control deadline (default 30s), не
унаследованный уже отменённый startup token. Hook должен уметь очищать
частичную инициализацию. Ошибки сохраняются как hook index, Step, error_code;
SIZE_MAX означает глобальный шаг. Храним первую ошибку как Result и все
последующие в errors(), без сырых сообщений.

Normal shutdown:

1. Phase stopping: readiness off до прекращения приёма соединений.
2. Runtime::request_stop сигнализирует runtime token; scheduler shutdown/join
   отменяет расписания и запрашивает stop уже допущенных jobs.
3. Reverse quiesce hooks: прекратить external admission (например Server),
   сохранить необходимые workers/DB/Asio пока pending replies завершаются.
4. Pool shutdown(drain) и wait_idle до deadline; при ошибке переход в cancel.
   При explicit cancel — сразу cancel. Затем join всех workers.
5. Reverse stop hooks: уничтожить server/clients/pools и остановить внешний
   executor/log в правильном порядке. Hook cleanup не должен требовать
   принятия новой задачи на уже закрытом Pool. Все cleanup hooks вызываются
   даже после ошибки предыдущих, получают исходный shutdown Control.
6. Phase stopped при успехе, failed при ошибках. Повторный shutdown
   возвращает предыдущий результат, не исполняет hooks снова.

Приложение обязано обеспечить время жизни executor при drain HTTP/WS и DB
сессий до join. Runtime token — сигнал начала остановки, не токен graceful
drain; если task приняла его как внешний stop, она может отмениться даже
при режиме drain. Tasks, которые должны дописать журнал, получают отдельный
Control. Shutdown hooks не должны reenter lifecycle. Hook может вызвать
request_stop, но не shutdown/start/join. request_stop потокобезопасен,
владелец отдельно наблюдает token/сигнал и вызывает shutdown.

Без принудительного убийства C++ потока невозможно гарантировать hard
shutdown timeout. Дедлайн ограничивает admission/drain/кооперативные
операции; join/cleanup могут ждать дольше. systemd TimeoutStopSec должен
соответствовать приложению; SIGKILL извне не запускает C++ деструкторы.
Не притворяться, что drain гарантирует fsync удалённой системы. Для
неоднозначных финансовых операций использовать журнал этапа 9.

## 11. Проверки

Новые unit tests: qxslib.concurrency, qxslib.process, qxslib.metrics,
qxslib.health, qxslib.cli, qxslib.runtime. Все работают и в Release (без
assert). Process fixture — тот же C++ executable в child режиме; реальные
pipes, сигналы, waitid, SIGKILL и inherited pipe cleanup. Test-only subreaper
собирает orphan после проверки process group; production не меняет
subreaper policy. Новые внешние consumers проверяют PUBLIC interface,
транзитивные зависимости и отсутствие старых targets.

На этапе 12 будет проведена единая приёмка с Debug/Release, ASan/UBSan,
TSan, изолированными компонентами, всеми consumers, umask и stress.
PostgreSQL real test из этапа 9 обязателен, skipped не считается успехом.

## 12. Официальные источники

- https://man7.org/linux/man-pages/man3/posix_spawn.3.html
- https://man7.org/linux/man-pages/man2/wait.2.html
- https://man7.org/linux/man-pages/man2/signalfd.2.html
- https://sourceware.org/pipermail/libc-announce/2021/000032.html
- https://cliutils.github.io/CLI11/book-basics.html
- https://github.com/CLIUtils/CLI11/tree/v2.4.2/include/CLI
- https://prometheus.io/docs/instrumenting/exposition_formats/
- https://prometheus.io/docs/instrumenting/writing_clientlibs/
