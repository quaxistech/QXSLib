#pragma once

// ============================================================
// QXSLib — публичный интерфейс журналирования.
//
// Модуль предоставляет:
//
// - синхронное и асинхронное журналирование;
// - ограниченную очередь spdlog;
// - независимое владение рабочими потоками;
// - структурированные диагностические события;
// - явную классификацию публичных данных;
// - потокобезопасные счётчики;
// - ограничение повторяющихся сообщений;
// - управляемое завершение работы.
//
// Библиотека не регистрирует глобальные логгеры spdlog
// и не управляет глобальным thread pool.
// ============================================================

#include <qxs/result.hpp>

// Публичный интерфейс позволяет передавать штатные
// потокобезопасные sinks библиотеки spdlog.
//
// Поэтому spdlog является PUBLIC-зависимостью QXS::log.
#include <spdlog/common.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <optional>
#include <source_location>
#include <span>
#include <string_view>
#include <variant>
#include <vector>

namespace qxs
{
    // ========================================================
    // Ограничения публичного контракта.
    // ========================================================

    // inline constexpr позволяет определить константу
    // непосредственно в заголовочном файле.
    //
    // Все единицы трансляции получают одно согласованное
    // определение без нарушения One Definition Rule.
    inline constexpr std::size_t log_max_identifier_bytes = 64;

    inline constexpr std::size_t log_max_text_bytes = 1024;

    inline constexpr std::size_t log_max_fields = 16;

    inline constexpr std::size_t log_max_repeat_groups = 64;

    // ========================================================
    // Уровни журналирования.
    // ========================================================

    enum class LogLevel : std::uint8_t
    {
        trace,
        debug,
        info,
        warn,
        error,
        critical,

        // off используется для отключения журналирования.
        //
        // Это порог фильтрации, а не допустимый уровень
        // отдельного диагностического события.
        off
    };

    enum class LogMode : std::uint8_t
    {
        synchronous,
        asynchronous
    };

    enum class LogOverflow : std::uint8_t
    {
        // Producer ожидает свободного места в очереди.
        //
        // Строгий дедлайн ожидания отсутствует.
        block,

        // Новая запись вытесняет старейшую запись.
        overrun_oldest,

        // При заполнении очереди новая запись отбрасывается.
        discard_new
    };

    // ========================================================
    // Классификация диагностических данных.
    // ========================================================

    // PublicText не владеет строкой.
    //
    // Он явно обозначает, что вызывающий код проверил данные
    // и разрешает их помещение в журнал.
    //
    // explicit запрещает неявное преобразование произвольной
    // строки в PublicText.
    //
    // Важно:
    //
    // Это не автоматический анализатор секретов.
    // Ответственность за классификацию остаётся у приложения.
    class PublicText final
    {
    public:

        explicit constexpr PublicText(
            std::string_view value
        ) noexcept
            : value_(value)
        {
        }

        [[nodiscard]]
        constexpr std::string_view value() const noexcept
        {
            return value_;
        }

    private:

        std::string_view value_;
    };

    // Маркер скрытого поля.
    //
    // Объект не принимает и не хранит исходный секрет.
    // Это принципиально отличается от функции, которая
    // получает пароль и затем заменяет его звёздочками.
    struct Redacted final
    {
    };

    // std::variant — стандартный типобезопасный контейнер,
    // содержащий ровно одну из перечисленных альтернатив.
    //
    // В отличие от union он самостоятельно отслеживает,
    // какой тип значения в данный момент активен.
    //
    // float и double намеренно отсутствуют.
    // Для точных финансовых величин используем целые числа
    // с явным масштабом либо публичное десятичное представление.
    using LogValue = std::variant<
        PublicText,
        Redacted,
        bool,
        std::int64_t,
        std::uint64_t
    >;

    struct LogField
    {
        std::string_view name;

        LogValue value;
    };

    // ========================================================
    // Результат отдельного вызова.
    // ========================================================

    enum class LogStatus : std::uint8_t
    {
        // Вызов передан backend spdlog без обнаруженной
        // ошибки в текущем потоке.
        //
        // Для асинхронного режима это НЕ подтверждение
        // помещения в очередь или доставки в sink.
        //
        // При lossy-политике запись может быть отброшена.
        submitted,

        // Событие не прошло фильтрацию уровня.
        filtered,

        // Событие подавлено ограничителем повторов.
        suppressed,

        // Некорректный идентификатор, поле или размер.
        invalid,

        // Контекст прекращает либо завершил работу.
        rejected,

        // Ошибка подготовки или передачи события,
        // либо обнаруженная синхронная ошибка backend.
        failed
    };

    enum class LogFlushStatus : std::uint8_t
    {
        // Асинхронная команда передана spdlog.
        //
        // Команда также подчиняется overflow policy.
        submitted,

        // Синхронный flush завершился без обнаруженной ошибки.
        //
        // Не является гарантией физической записи на диск.
        completed,

        rejected,
        failed
    };

    // ========================================================
    // Настройки контекста.
    // ========================================================

    struct LogOptions
    {
        LogMode mode = LogMode::asynchronous;

        LogOverflow overflow = LogOverflow::discard_new;

        std::size_t queue_capacity = 8192;

        std::size_t workers = 1;

        // Максимальный размер сериализованного payload.
        //
        // Служебный префикс spdlog, содержащий timestamp,
        // уровень и имя компонента, сюда не входит.
        std::size_t max_payload_bytes = 4096;

        // Ограничиваем число логгеров, принадлежащих
        // одному контексту.
        std::size_t max_loggers = 64;
    };

    // ========================================================
    // Настройки отдельного логгера.
    // ========================================================

    struct LoggerOptions
    {
        LogLevel level = LogLevel::info;

        // flush_on выполняется внутри backend при обработке
        // соответствующей записи.
        //
        // В асинхронном режиме это позволяет не отправлять
        // отдельную flush-команду после каждого события.
        LogLevel flush_on = LogLevel::error;

        // Каждая позиция в векторе соответствует одной
        // заранее выделенной логической группе повторов.
        //
        // Например:
        //
        // group 0 — повторяющиеся сетевые тайм-ауты;
        // group 1 — повторяющиеся ошибки DNS.
        //
        // Пустой вектор отключает ограничение повторов.
        //
        // Группы создаются при создании логгера.
        // Недоверенные динамические ключи не создают
        // новые записи во внутренних контейнерах.
        std::vector<std::chrono::milliseconds> repeat_windows;

        // Добавление имени исходного файла и номера строки.
        //
        // По умолчанию отключено, чтобы не раскрывать
        // сведения об исходном коде без необходимости.
        bool include_source = false;
    };

    // ========================================================
    // Метрики отдельного логгера.
    // ========================================================

    struct LoggerStats
    {
        std::uint64_t submitted = 0;
        std::uint64_t filtered = 0;
        std::uint64_t suppressed = 0;
        std::uint64_t invalid = 0;
        std::uint64_t rejected = 0;
        std::uint64_t failed = 0;

        std::uint64_t flush_requests = 0;
        std::uint64_t flush_rejected = 0;
        std::uint64_t flush_failed = 0;

        // Ошибки, сообщённые spdlog в producer-потоке
        // при использовании асинхронного режима.
        std::uint64_t dispatch_errors = 0;

        // Ошибки обработки сообщений и flush в sinks.
        std::uint64_t backend_errors = 0;

        // Количество подавленных событий, ещё не включённых
        // в следующую успешно переданную сводку группы.
        std::uint64_t pending_suppressed = 0;
    };

    // ========================================================
    // Метрики общего контекста.
    // ========================================================

    struct LogContextStats
    {
        bool accepting = false;

        bool closed = false;

        std::size_t queue_capacity = 0;

        std::size_t workers = 0;

        // Текущее количество ожидающих команд.
        //
        // Не включает команды, уже извлечённые workers.
        std::size_t queued = 0;

        // Счётчики относятся ко всему пулу.
        //
        // Они включают потерянные команды журналирования
        // и потерянные явные flush-команды.
        std::size_t overrun_oldest = 0;

        std::size_t discarded_new = 0;

        std::size_t logger_count = 0;

        std::uint64_t dispatch_errors = 0;

        std::uint64_t backend_errors = 0;

        // Ошибки непосредственного финального flush,
        // выполненного после остановки всех workers.
        std::uint64_t final_flush_errors = 0;
    };

    // ========================================================
    // Скрытые детали реализации.
    // ========================================================

    namespace log_detail
    {
        struct ContextState;
        struct LoggerState;
    }

    class LogContext;

    // ========================================================
    // Logger — копируемый handle логгера.
    // ========================================================

    class Logger final
    {
    public:

        // Копирование handle не создаёт новый backend,
        // дополнительную очередь или дополнительные workers.
        //
        // Все копии обращаются к одному состоянию.
        Logger(const Logger&) noexcept = default;

        Logger& operator=(const Logger&) noexcept = default;

        ~Logger() = default;

        // Быстрая предварительная проверка.
        //
        // Применяется до формирования дорогостоящих
        // диагностических данных.
        //
        // Это подсказка, а не резервирование места в очереди.
        // Между should_log() и log() уровень может измениться.
        [[nodiscard]]
        bool should_log(LogLevel level) const noexcept;

        // Потокобезопасное изменение порога фильтрации.
        [[nodiscard]]
        Result<void> set_level(LogLevel level) const;

        [[nodiscard]]
        LogLevel level() const noexcept;

        // Удобный интерфейс для статического набора полей.
        //
        // initializer_list используется только в пределах
        // текущего синхронного producer-вызова.
        //
        // В очередь не передаются указатели на его элементы.
        [[nodiscard]]
        LogStatus log(
            LogLevel level,
            std::string_view event,
            PublicText message,
            std::initializer_list<LogField> fields = {},
            std::optional<std::size_t> repeat_group = std::nullopt,
            std::source_location source =
                std::source_location::current()
        ) const noexcept;

        // Интерфейс для динамического набора полей,
        // например std::array или std::vector.
        //
        // std::span представляет непрерывную последовательность
        // объектов, не владея её памятью.
        //
        // Все данные должны оставаться валидными до возврата
        // из функции.
        [[nodiscard]]
        LogStatus log_fields(
            LogLevel level,
            std::string_view event,
            PublicText message,
            std::span<const LogField> fields,
            std::optional<std::size_t> repeat_group = std::nullopt,
            std::source_location source =
                std::source_location::current()
        ) const noexcept;

        [[nodiscard]]
        LogFlushStatus flush() const noexcept;

        [[nodiscard]]
        LoggerStats stats() const noexcept;

    private:

        friend class LogContext;

        Logger(
            std::shared_ptr<log_detail::ContextState> context,
            std::shared_ptr<log_detail::LoggerState> state
        ) noexcept;

        std::shared_ptr<log_detail::ContextState> context_;

        std::shared_ptr<log_detail::LoggerState> state_;
    };

    // ========================================================
    // LogContext — владелец жизненного цикла журналирования.
    // ========================================================

    class LogContext final
    {
    public:

        // Если список sinks пуст, создаётся штатный stderr
        // sink с дополнительной проверкой stdio error flag.
        //
        // Передаваемые sinks должны быть потокобезопасными
        // и выделенными исключительно этому контексту.
        //
        // После передачи запрещается изменять их formatter,
        // уровень и внутреннюю конфигурацию параллельно
        // с работой контекста.
        [[nodiscard]]
        static Result<std::unique_ptr<LogContext>> create(
            LogOptions options = {},
            std::vector<spdlog::sink_ptr> sinks = {}
        );

        LogContext(const LogContext&) = delete;

        LogContext& operator=(const LogContext&) = delete;

        LogContext(LogContext&&) = delete;

        LogContext& operator=(LogContext&&) = delete;

        // RAII: уничтожение контекста инициирует shutdown.
        ~LogContext();

        [[nodiscard]]
        Result<Logger> create_logger(
            std::string_view component,
            const LoggerOptions& options = {}
        );

        [[nodiscard]]
        LogContextStats stats() const;

        // Идемпотентное штатное завершение.
        //
        // Новые события отклоняются.
        // Уже выполняющиеся producer-вызовы завершаются.
        // Оставшиеся команды обрабатываются.
        // Workers завершаются.
        // Sinks непосредственно сбрасываются.
        //
        // Ограниченное время завершения не гарантируется.
        //
        // Запрещается вызывать shutdown из собственного sink.
        [[nodiscard]]
        LogContextStats shutdown();

    private:

        explicit LogContext(
            std::shared_ptr<log_detail::ContextState> state
        ) noexcept;

        std::shared_ptr<log_detail::ContextState> state_;
    };
}
