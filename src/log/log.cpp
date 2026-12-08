#include <qxs/log.hpp>

#include "event_format.hpp"
#include "repeat_window.hpp"

#include <spdlog/async_logger.h>
#include <spdlog/details/thread_pool.h>
#include <spdlog/logger.h>
#include <spdlog/pattern_formatter.h>
#include <spdlog/sinks/sink.h>
#include <spdlog/sinks/stdout_sinks.h>
#include <spdlog/version.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <memory>
#include <mutex>
#include <new>
#include <shared_mutex>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

// ============================================================
// Проверяем именно версию фактически подключённых заголовков.
//
// Это важно, когда родительский проект предоставил собственную
// CMake-цель spdlog::spdlog, минуя наш find_package.
// ============================================================

#if SPDLOG_VERSION < SPDLOG_TO_VERSION(1, 15, 3) || \
    SPDLOG_VER_MAJOR != 1
    #error "QXSLib requires spdlog >= 1.15.3 in the 1.x series"
#endif

// Для восстановления ожидаемых ошибок нам необходима версия
// spdlog с поддержкой стандартных C++ exceptions.
#ifdef SPDLOG_NO_EXCEPTIONS
    #error "QXSLib requires spdlog exceptions"
#endif

#ifdef SPDLOG_NO_ATOMIC_LEVELS
    #error "QXSLib requires atomic spdlog levels"
#endif

namespace qxs::log_detail
{
    // ========================================================
    // Счётчики отдельного логгера.
    //
    // std::atomic гарантирует атомарное выполнение операций
    // над отдельным счётчиком при конкурентном доступе.
    //
    // Обычный uint64_t здесь был бы некорректен:
    // одновременный инкремент несколькими потоками создавал
    // бы data race и undefined behavior.
    // ========================================================

    struct Counters final
    {
        std::atomic<std::uint64_t> submitted{0};
        std::atomic<std::uint64_t> filtered{0};
        std::atomic<std::uint64_t> suppressed{0};
        std::atomic<std::uint64_t> invalid{0};
        std::atomic<std::uint64_t> rejected{0};
        std::atomic<std::uint64_t> failed{0};

        std::atomic<std::uint64_t> flush_requests{0};
        std::atomic<std::uint64_t> flush_rejected{0};
        std::atomic<std::uint64_t> flush_failed{0};

        std::atomic<std::uint64_t> dispatch_errors{0};
        std::atomic<std::uint64_t> backend_errors{0};

        std::atomic<std::uint64_t> pending_suppressed{0};
    };

    // ========================================================
    // Одна логическая группа ограничения повторов.
    //
    // Каждый slot имеет собственный mutex.
    //
    // Это позволяет разным группам работать независимо,
    // не создавая общий эксклюзивный mutex на весь логгер.
    // ========================================================

    struct RepeatSlot final
    {
        std::mutex mutex;

        RepeatWindow window;

        std::chrono::milliseconds interval{0};
    };

    // ========================================================
    // Состояние одного логгера.
    // ========================================================

    struct LoggerState final
    {
        LoggerState(
            std::string_view component,
            const LoggerOptions& options
        )
            : name(component),
              threshold(options.level),
              include_source(options.include_source),
              counters(std::make_shared<Counters>()),
              repeat_slots(options.repeat_windows.size())
        {
            // vector создаётся сразу требуемого размера.
            //
            // RepeatSlot содержит std::mutex, который нельзя
            // копировать и перемещать.
            //
            // Поэтому после создания vector не изменяем
            // его размер и не выполняем push_back().
            for (std::size_t index = 0;
                 index < repeat_slots.size();
                 ++index)
            {
                repeat_slots[index].interval =
                    options.repeat_windows[index];
            }
        }

        const std::string name;

        // Собственный атомарный порог позволяет избежать
        // двойной динамической фильтрации.
        //
        // Backend spdlog всегда настроен на trace.
        // Решение о принятии события принимает QXSLib.
        std::atomic<LogLevel> threshold;

        const bool include_source;

        std::shared_ptr<Counters> counters;

        std::vector<RepeatSlot> repeat_slots;

        // Доступ к этому указателю защищён gate контекста.
        //
        // После shutdown он сбрасывается, но статистика
        // и handle Logger остаются валидными.
        std::shared_ptr<spdlog::logger> backend;
    };

    // ========================================================
    // Общее состояние контекста.
    // ========================================================

    struct ContextState final
    {
        explicit ContextState(LogOptions configuration)
            : options(configuration)
        {
        }

        const LogOptions options;

        // Быстрый флаг закрытия admission.
        //
        // После установки false новые операции не должны
        // начинать длительную подготовку события.
        std::atomic<bool> accepting{true};

        // std::shared_mutex допускает несколько одновременно
        // работающих readers либо одного writer.
        //
        // Producer получает shared_lock.
        // Создание логгера и shutdown — unique_lock.
        //
        // Producer-вызовы не сериализуются одним
        // эксклюзивным mutex на всём пути журналирования.
        mutable std::shared_mutex gate;

        // Следующие поля защищены gate.
        bool closed = false;

        std::size_t final_overrun = 0;

        std::size_t final_discarded = 0;

        std::uint64_t final_flush_errors = 0;

        std::vector<spdlog::sink_ptr> sinks;

        // Контекст сохраняет логгеры до shutdown.
        //
        // Ограничение max_loggers предотвращает неограниченный
        // рост этого контейнера.
        std::vector<std::shared_ptr<LoggerState>> loggers;

        // Единственный внешний strong owner пула.
        //
        // spdlog::async_logger содержит weak_ptr на пул.
        //
        // Во время передачи сообщения spdlog временно
        // получает strong reference через weak_ptr::lock().
        //
        // После получения эксклюзивного gate ни одного
        // такого producer-вызова уже не выполняется.
        std::shared_ptr<spdlog::details::thread_pool> pool;
    };

    namespace
    {
        // ====================================================
        // Ограничения конфигурации.
        // ====================================================

        constexpr std::size_t max_queue_capacity = 65536;

        constexpr std::size_t max_workers = 8;

        constexpr std::size_t min_payload_bytes = 256;

        constexpr std::size_t max_payload_bytes = 16384;

        constexpr std::size_t max_context_loggers = 256;

        constexpr std::size_t max_context_sinks = 8;

        constexpr std::size_t queue_payload_budget =
            64U * 1024U * 1024U;

        constexpr auto max_repeat_interval =
            std::chrono::hours(24);

        constexpr std::string_view output_pattern =
            "ts=%Y-%m-%dT%H:%M:%S.%fZ "
            "level=%l component=%n tid=%t %v";

        // ====================================================
        // Атомарные счётчики.
        //
        // memory_order_relaxed обеспечивает атомарность,
        // но не устанавливает дополнительного порядка доступа
        // к другим объектам памяти.
        //
        // Для статистики этого достаточно: счётчик не является
        // сигналом публикации других данных.
        // ====================================================

        void increment(
            std::atomic<std::uint64_t>& counter
        ) noexcept
        {
            counter.fetch_add(
                1,
                std::memory_order_relaxed
            );
        }

        [[nodiscard]]
        std::uint64_t read_counter(
            const std::atomic<std::uint64_t>& counter
        ) noexcept
        {
            return counter.load(
                std::memory_order_relaxed
            );
        }

        // ====================================================
        // Преобразование уровней и политик.
        //
        // Не полагаемся на совпадение числовых значений enum
        // QXSLib и spdlog.
        // ====================================================

        [[nodiscard]]
        bool valid_level(LogLevel level) noexcept
        {
            switch (level)
            {
                case LogLevel::trace:
                case LogLevel::debug:
                case LogLevel::info:
                case LogLevel::warn:
                case LogLevel::error:
                case LogLevel::critical:
                case LogLevel::off:
                    return true;
            }

            return false;
        }

        [[nodiscard]]
        bool event_level(LogLevel level) noexcept
        {
            return valid_level(level) &&
                level != LogLevel::off;
        }

        [[nodiscard]]
        spdlog::level::level_enum to_spdlog_level(
            LogLevel level
        ) noexcept
        {
            switch (level)
            {
                case LogLevel::trace:
                    return spdlog::level::trace;

                case LogLevel::debug:
                    return spdlog::level::debug;

                case LogLevel::info:
                    return spdlog::level::info;

                case LogLevel::warn:
                    return spdlog::level::warn;

                case LogLevel::error:
                    return spdlog::level::err;

                case LogLevel::critical:
                    return spdlog::level::critical;

                case LogLevel::off:
                    return spdlog::level::off;
            }

            return spdlog::level::off;
        }

        [[nodiscard]]
        bool valid_overflow(LogOverflow overflow) noexcept
        {
            switch (overflow)
            {
                case LogOverflow::block:
                case LogOverflow::overrun_oldest:
                case LogOverflow::discard_new:
                    return true;
            }

            return false;
        }

        [[nodiscard]]
        spdlog::async_overflow_policy to_spdlog_overflow(
            LogOverflow overflow
        ) noexcept
        {
            switch (overflow)
            {
                case LogOverflow::block:
                    return
                        spdlog::async_overflow_policy::block;

                case LogOverflow::overrun_oldest:
                    return
                        spdlog::async_overflow_policy::overrun_oldest;

                case LogOverflow::discard_new:
                    return
                        spdlog::async_overflow_policy::discard_new;
            }

            return spdlog::async_overflow_policy::discard_new;
        }

        [[nodiscard]]
        bool passes_threshold(
            LogLevel event,
            LogLevel threshold
        ) noexcept
        {
            return event_level(event) &&
                threshold != LogLevel::off &&
                event >= threshold;
        }

        // ====================================================
        // Валидация настроек.
        // ====================================================

        [[nodiscard]]
        bool valid_context_options(
            const LogOptions& options
        ) noexcept
        {
            if (options.mode != LogMode::synchronous &&
                options.mode != LogMode::asynchronous)
            {
                return false;
            }

            if (!valid_overflow(options.overflow))
            {
                return false;
            }

            if (options.max_payload_bytes < min_payload_bytes ||
                options.max_payload_bytes > max_payload_bytes)
            {
                return false;
            }

            if (options.max_loggers == 0 ||
                options.max_loggers > max_context_loggers)
            {
                return false;
            }

            // В синхронном режиме пул отсутствует.
            // Его настройки не используются.
            if (options.mode == LogMode::synchronous)
            {
                return true;
            }

            if (options.queue_capacity == 0 ||
                options.queue_capacity > max_queue_capacity ||
                options.workers == 0 ||
                options.workers > max_workers)
            {
                return false;
            }

            // Учитываем:
            //
            // - элементы очереди;
            // - выполняемые workers сообщения;
            // - дополнительный элемент кольцевого буфера.
            //
            // Это консервативная проверка полезных данных,
            // а не обещание точного ограничения RSS.
            const auto slots =
                options.queue_capacity +
                options.workers +
                1;

            const auto bytes_per_slot =
                options.max_payload_bytes +
                log_max_identifier_bytes;

            // Проверяем делением, не вычисляя потенциально
            // переполняющееся произведение.
            return
                slots <=
                queue_payload_budget / bytes_per_slot;
        }

        [[nodiscard]]
        bool valid_logger_options(
            const LoggerOptions& options
        ) noexcept
        {
            if (!valid_level(options.level) ||
                !valid_level(options.flush_on) ||
                options.repeat_windows.size() >
                    log_max_repeat_groups)
            {
                return false;
            }

            for (const auto interval : options.repeat_windows)
            {
                if (interval <=
                        std::chrono::milliseconds::zero() ||
                    interval > max_repeat_interval)
                {
                    return false;
                }
            }

            return true;
        }

        // ====================================================
        // Преобразование исключения в Result.
        //
        // Функцию разрешено вызывать только из catch-блока,
        // когда имеется активное исключение.
        //
        // Текст exception.what() намеренно не записывается
        // в журнал: сторонняя библиотека может включить
        // туда чувствительный путь или диагностические данные.
        // ====================================================

        [[nodiscard]]
        std::error_code current_exception_error() noexcept
        {
            try
            {
                throw;
            }
            catch (const std::bad_alloc&)
            {
                return std::make_error_code(
                    std::errc::not_enough_memory
                );
            }
            catch (const std::system_error& error)
            {
                return error.code();
            }
            catch (...)
            {
                return std::make_error_code(
                    std::errc::io_error
                );
            }
        }

        // ====================================================
        // Штатный stderr sink с дополнительной проверкой.
        //
        // В исследованной версии spdlog Linux-реализация
        // stdout_sink_base не проверяет все возвращаемые
        // результаты stdio-операций.
        //
        // Используем готовую реализацию spdlog, включая
        // форматирование и mutex, но дополнительно проверяем
        // установленный на FILE* индикатор ошибки.
        //
        // Индикатор sticky: он может отражать предыдущую
        // ошибку stderr, в том числе другого его пользователя.
        //
        // Намеренно не вызываем clearerr(), поскольку stderr
        // принадлежит всему процессу.
        // ====================================================

        class CheckedStderrSink final
            : public spdlog::sinks::stderr_sink_mt
        {
        public:

            void log(
                const spdlog::details::log_msg& message
            ) override
            {
                spdlog::sinks::stderr_sink_mt::log(message);

                check_error();
            }

            void flush() override
            {
                spdlog::sinks::stderr_sink_mt::flush();

                check_error();
            }

        private:

            static void check_error()
            {
                if (std::ferror(stderr) != 0)
                {
                    throw std::runtime_error(
                        "stderr stream error"
                    );
                }
            }
        };

        // ====================================================
        // Контекст ошибки конкретного producer-вызова.
        //
        // spdlog::logger::log() возвращает void.
        // Ошибки могут сообщаться через error handler.
        //
        // Нам необходимо отличить ошибку текущего вызова
        // от ошибки другого producer или background worker.
        //
        // thread_local создаёт отдельную переменную
        // для каждого потока выполнения.
        //
        // Благодаря этому ошибка другого потока не может
        // ошибочно изменить результат текущего вызова.
        // ====================================================

        class Attempt final
        {
        public:

            explicit Attempt(Counters& owner) noexcept
                : owner_(&owner),
                  previous_(current_)
            {
                current_ = this;
            }

            Attempt(const Attempt&) = delete;

            Attempt& operator=(const Attempt&) = delete;

            ~Attempt()
            {
                current_ = previous_;
            }

            [[nodiscard]]
            bool failed() const noexcept
            {
                return failed_;
            }

            static bool mark_current(
                const Counters* owner
            ) noexcept
            {
                if (current_ != nullptr &&
                    current_->owner_ == owner)
                {
                    current_->failed_ = true;

                    return true;
                }

                return false;
            }

        private:

            Counters* owner_;

            Attempt* previous_;

            bool failed_ = false;

            inline static thread_local Attempt* current_ =
                nullptr;
        };

        // ====================================================
        // Установка обработчика ошибок.
        //
        // Захватываем shared_ptr<Counters> по значению.
        //
        // Не захватываем this, LoggerState& или ContextState&.
        //
        // Очередь spdlog может сохранять backend-логгер дольше,
        // чем существует исходный handle Logger.
        // ====================================================

        void configure_error_handler(
            spdlog::logger& backend,
            std::shared_ptr<Counters> counters,
            LogMode mode
        )
        {
            backend.set_error_handler(
                [counters = std::move(counters), mode](
                    const std::string&
                ) noexcept
                {
                    // Не выводим переданный spdlog текст ошибки.
                    //
                    // Не выполняем рекурсивное журналирование.
                    // Не выделяем собственную динамическую память.
                    const bool current_attempt =
                        Attempt::mark_current(counters.get());

                    if (mode == LogMode::asynchronous &&
                        current_attempt)
                    {
                        increment(counters->dispatch_errors);
                    }
                    else
                    {
                        increment(counters->backend_errors);
                    }
                }
            );
        }

        // ====================================================
        // Снимки статистики.
        //
        // Каждый счётчик читается атомарно.
        //
        // Однако совокупность счётчиков не является одной
        // атомарной транзакцией: между чтениями могут
        // завершиться дополнительные операции.
        // ====================================================

        [[nodiscard]]
        LoggerStats logger_snapshot(
            const Counters& counters
        ) noexcept
        {
            return LoggerStats
            {
                .submitted = read_counter(counters.submitted),
                .filtered = read_counter(counters.filtered),
                .suppressed = read_counter(counters.suppressed),
                .invalid = read_counter(counters.invalid),
                .rejected = read_counter(counters.rejected),
                .failed = read_counter(counters.failed),

                .flush_requests =
                    read_counter(counters.flush_requests),

                .flush_rejected =
                    read_counter(counters.flush_rejected),

                .flush_failed =
                    read_counter(counters.flush_failed),

                .dispatch_errors =
                    read_counter(counters.dispatch_errors),

                .backend_errors =
                    read_counter(counters.backend_errors),

                .pending_suppressed =
                    read_counter(counters.pending_suppressed)
            };
        }

        // Вызывающий код уже должен удерживать shared_lock
        // или unique_lock на ContextState::gate.
        [[nodiscard]]
        LogContextStats context_snapshot_locked(
            const ContextState& context
        )
        {
            LogContextStats result;

            result.accepting = context.accepting.load(
                std::memory_order_acquire
            );

            result.closed = context.closed;

            result.logger_count = context.loggers.size();

            result.final_flush_errors =
                context.final_flush_errors;

            if (context.options.mode == LogMode::asynchronous)
            {
                result.queue_capacity =
                    context.options.queue_capacity;

                result.workers =
                    context.options.workers;
            }

            if (context.pool)
            {
                result.queued =
                    context.pool->queue_size();

                result.overrun_oldest =
                    context.pool->overrun_counter();

                result.discarded_new =
                    context.pool->discard_counter();
            }
            else
            {
                result.overrun_oldest =
                    context.final_overrun;

                result.discarded_new =
                    context.final_discarded;
            }

            for (const auto& logger : context.loggers)
            {
                result.dispatch_errors += read_counter(
                    logger->counters->dispatch_errors
                );

                result.backend_errors += read_counter(
                    logger->counters->backend_errors
                );
            }

            return result;
        }

        // ====================================================
        // Завершение отдельного log-вызова.
        // ====================================================

        [[nodiscard]]
        LogStatus finish(
            Counters& counters,
            LogStatus status
        ) noexcept
        {
            switch (status)
            {
                case LogStatus::submitted:
                    increment(counters.submitted);
                    break;

                case LogStatus::filtered:
                    increment(counters.filtered);
                    break;

                case LogStatus::suppressed:
                    increment(counters.suppressed);
                    break;

                case LogStatus::invalid:
                    increment(counters.invalid);
                    break;

                case LogStatus::rejected:
                    increment(counters.rejected);
                    break;

                case LogStatus::failed:
                    increment(counters.failed);
                    break;
            }

            return status;
        }

        // ====================================================
        // Передача события в spdlog.
        //
        // Timestamp получен на producer, до сериализации
        // события и ожидания очереди.
        //
        // Используем перегрузку log() с явным timestamp
        // и готовым string_view, а не строкой формата.
        //
        // source_loc передаётся пустым: сведения об исходном
        // файле уже безопасно включены в payload.
        //
        // В async-режиме spdlog копирует payload и имя логгера
        // в собственный log_msg_buffer.
        // ====================================================

        [[nodiscard]]
        LogStatus submit_event(
            LoggerState& state,
            LogLevel level,
            spdlog::log_clock::time_point event_time,
            const std::string& payload
        )
        {
            Attempt attempt(*state.counters);

            state.backend->log(
                event_time,
                spdlog::source_loc{},
                to_spdlog_level(level),
                spdlog::string_view_t(
                    payload.data(),
                    payload.size()
                )
            );

            if (attempt.failed())
            {
                return LogStatus::failed;
            }

            // Для lossy overflow spdlog не сообщает через
            // возвращаемое значение, была ли принята именно
            // текущая запись.
            //
            // Поэтому результат называется submitted,
            // а не delivered или persisted.
            return LogStatus::submitted;
        }
    }
}

// ============================================================
// Реализация публичного интерфейса.
// ============================================================

namespace qxs
{
    using namespace log_detail;

    // ========================================================
    // Logger.
    // ========================================================

    Logger::Logger(
        std::shared_ptr<ContextState> context,
        std::shared_ptr<LoggerState> state
    ) noexcept
        : context_(std::move(context)),
          state_(std::move(state))
    {
    }

    bool Logger::should_log(LogLevel level) const noexcept
    {
        if (!context_->accepting.load(
                std::memory_order_acquire))
        {
            return false;
        }

        const auto threshold = state_->threshold.load(
            std::memory_order_relaxed
        );

        return passes_threshold(level, threshold);
    }

    Result<void> Logger::set_level(LogLevel level) const
    {
        if (!valid_level(level))
        {
            return std::unexpected(
                std::make_error_code(
                    std::errc::invalid_argument
                )
            );
        }

        if (!context_->accepting.load(
                std::memory_order_acquire))
        {
            return std::unexpected(
                std::make_error_code(
                    std::errc::operation_canceled
                )
            );
        }

        try
        {
            std::shared_lock lock(context_->gate);

            if (!context_->accepting.load(
                    std::memory_order_acquire))
            {
                return std::unexpected(
                    std::make_error_code(
                        std::errc::operation_canceled
                    )
                );
            }

            // Уровень — независимое атомарное значение.
            //
            // Для его публикации не требуется передавать
            // состояние других объектов.
            state_->threshold.store(
                level,
                std::memory_order_relaxed
            );

            return {};
        }
        catch (...)
        {
            return std::unexpected(
                current_exception_error()
            );
        }
    }

    LogLevel Logger::level() const noexcept
    {
        return state_->threshold.load(
            std::memory_order_relaxed
        );
    }

    LogStatus Logger::log(
        LogLevel level,
        std::string_view event,
        PublicText message,
        std::initializer_list<LogField> fields,
        std::optional<std::size_t> repeat_group,
        std::source_location source
    ) const noexcept
    {
        return log_fields(
            level,
            event,
            message,
            std::span<const LogField>(
                fields.begin(),
                fields.size()
            ),
            repeat_group,
            source
        );
    }

    LogStatus Logger::log_fields(
        LogLevel level,
        std::string_view event,
        PublicText message,
        std::span<const LogField> fields,
        std::optional<std::size_t> repeat_group,
        std::source_location source
    ) const noexcept
    {
        auto& counters = *state_->counters;

        // ====================================================
        // Быстрый admission и фильтрация.
        //
        // Отфильтрованные сообщения не сериализуются.
        // Не выделяем память и не блокируем gate для них.
        // ====================================================

        if (!context_->accepting.load(
                std::memory_order_acquire))
        {
            return finish(counters, LogStatus::rejected);
        }

        if (!event_level(level))
        {
            return finish(counters, LogStatus::invalid);
        }

        const auto threshold = state_->threshold.load(
            std::memory_order_relaxed
        );

        if (!passes_threshold(level, threshold))
        {
            return finish(counters, LogStatus::filtered);
        }

        // Фиксируем время возникновения события в producer.
        const auto event_time = spdlog::log_clock::now();

        try
        {
            // =================================================
            // Защита времени жизни backend.
            //
            // shared_lock допускает одновременно работающих
            // producers, но препятствует уничтожению backend
            // и thread pool во время текущего вызова.
            //
            // RAII автоматически освобождает блокировку
            // при выходе из области видимости и исключениях.
            // =================================================

            std::shared_lock context_lock(context_->gate);

            // Повторная проверка обязательна.
            //
            // shutdown мог начать работу после первой
            // проверки accepting, но до получения gate.
            if (!context_->accepting.load(
                    std::memory_order_acquire))
            {
                return finish(counters, LogStatus::rejected);
            }

            if (repeat_group &&
                *repeat_group >= state_->repeat_slots.size())
            {
                return finish(counters, LogStatus::invalid);
            }

            auto payload = format_event(
                event,
                message,
                fields,
                context_->options.max_payload_bytes,
                state_->include_source,
                source
            );

            if (!payload)
            {
                return finish(counters, LogStatus::invalid);
            }

            // =================================================
            // Обычный горячий путь.
            //
            // Без repeat_group не используется дополнительный
            // mutex ограничителя повторов.
            // =================================================

            if (!repeat_group)
            {
                return finish(
                    counters,
                    submit_event(
                        *state_,
                        level,
                        event_time,
                        *payload
                    )
                );
            }

            // =================================================
            // Путь события с ограничением повторов.
            //
            // Блокируется только выбранная группа логгера.
            //
            // Удерживаем lock до завершения submit, чтобы
            // два producer не могли одновременно пройти
            // одно и то же временное окно.
            // =================================================

            auto& slot =
                state_->repeat_slots[*repeat_group];

            std::lock_guard repeat_lock(slot.mutex);

            const auto now =
                RepeatWindow::Clock::now();

            if (slot.window.should_suppress(
                    now,
                    slot.interval))
            {
                slot.window.note_suppressed();

                increment(counters.pending_suppressed);

                return finish(
                    counters,
                    LogStatus::suppressed
                );
            }

            const auto pending = slot.window.pending();

            if (!append_repeat_metadata(
                    *payload,
                    context_->options.max_payload_bytes,
                    *repeat_group,
                    pending))
            {
                return finish(counters, LogStatus::invalid);
            }

            const auto result = submit_event(
                *state_,
                level,
                event_time,
                *payload
            );

            if (result == LogStatus::submitted)
            {
                // В lossy-режиме submitted не подтверждает
                // доставку сводки.
                //
                // Мы фиксируем успешную попытку передачи.
                // Если сводка потеряна очередью, cumulative
                // suppressed остаётся в статистике.
                slot.window.commit(now);

                counters.pending_suppressed.fetch_sub(
                    pending,
                    std::memory_order_relaxed
                );
            }

            return finish(counters, result);
        }
        catch (...)
        {
            // Не позволяем ожидаемым ошибкам журналирования
            // разрушать основной сетевой или рабочий поток.
            //
            // Не печатаем exception.what(), поскольку
            // его содержимое не классифицировано.
            return finish(counters, LogStatus::failed);
        }
    }

    LogFlushStatus Logger::flush() const noexcept
    {
        auto& counters = *state_->counters;

        if (!context_->accepting.load(
                std::memory_order_acquire))
        {
            increment(counters.flush_rejected);

            return LogFlushStatus::rejected;
        }

        try
        {
            std::shared_lock lock(context_->gate);

            if (!context_->accepting.load(
                    std::memory_order_acquire))
            {
                increment(counters.flush_rejected);

                return LogFlushStatus::rejected;
            }

            Attempt attempt(counters);

            // Для sync вызываются sinks непосредственно.
            //
            // Для async в очередь отправляется команда flush
            // с той же overflow policy, что и сообщения.
            state_->backend->flush();

            if (attempt.failed())
            {
                increment(counters.flush_failed);

                return LogFlushStatus::failed;
            }

            increment(counters.flush_requests);

            if (context_->options.mode ==
                LogMode::asynchronous)
            {
                return LogFlushStatus::submitted;
            }

            return LogFlushStatus::completed;
        }
        catch (...)
        {
            increment(counters.flush_failed);

            return LogFlushStatus::failed;
        }
    }

    LoggerStats Logger::stats() const noexcept
    {
        return logger_snapshot(*state_->counters);
    }

    // ========================================================
    // LogContext.
    // ========================================================

    LogContext::LogContext(
        std::shared_ptr<ContextState> state
    ) noexcept
        : state_(std::move(state))
    {
    }

    LogContext::~LogContext()
    {
        // Деструктор обеспечивает штатное завершение,
        // если приложение не вызвало shutdown явно.
        //
        // Для получения итоговой статистики приложение
        // должно вызывать shutdown самостоятельно.
        static_cast<void>(shutdown());
    }

    Result<std::unique_ptr<LogContext>> LogContext::create(
        LogOptions options,
        std::vector<spdlog::sink_ptr> sinks
    )
    {
        if (!valid_context_options(options) ||
            sinks.size() > max_context_sinks)
        {
            return std::unexpected(
                std::make_error_code(
                    std::errc::invalid_argument
                )
            );
        }

        // Отклоняем nullptr и повторную передачу одного
        // и того же sink в пределах текущего контекста.
        for (std::size_t index = 0;
             index < sinks.size();
             ++index)
        {
            if (!sinks[index])
            {
                return std::unexpected(
                    std::make_error_code(
                        std::errc::invalid_argument
                    )
                );
            }

            for (std::size_t previous = 0;
                 previous < index;
                 ++previous)
            {
                if (sinks[previous].get() ==
                    sinks[index].get())
                {
                    return std::unexpected(
                        std::make_error_code(
                            std::errc::invalid_argument
                        )
                    );
                }
            }
        }

        try
        {
            auto state =
                std::make_shared<ContextState>(options);

            if (sinks.empty())
            {
                sinks.push_back(
                    std::make_shared<CheckedStderrSink>()
                );
            }

            // Конфигурируем sinks только до запуска workers.
            //
            // Все sinks используют согласованный формат
            // и пропускают все допустимые уровни.
            //
            // Порог фильтрации устанавливается в Logger.
            for (auto& sink : sinks)
            {
                sink->set_level(spdlog::level::trace);

                sink->set_formatter(
                    std::make_unique<spdlog::pattern_formatter>(
                        std::string(output_pattern),
                        spdlog::pattern_time_type::utc
                    )
                );
            }

            state->sinks = std::move(sinks);

            // Резервируем контейнер логгеров заранее.
            // Это не создаёт сами логгеры.
            state->loggers.reserve(options.max_loggers);

            if (options.mode == LogMode::asynchronous)
            {
                // Создаём независимый пул.
                //
                // Не используем:
                //
                // spdlog::init_thread_pool();
                // spdlog::set_default_logger();
                // spdlog::register_logger();
                // spdlog::shutdown();
                state->pool =
                    std::make_shared<spdlog::details::thread_pool>(
                        options.queue_capacity,
                        options.workers
                    );
            }

            // Конструктор LogContext private.
            //
            // make_unique не имеет доступа к private
            // конструктору, поэтому используем new только
            // здесь и немедленно передаём владение unique_ptr.
            return std::unique_ptr<LogContext>(
                new LogContext(std::move(state))
            );
        }
        catch (...)
        {
            return std::unexpected(
                current_exception_error()
            );
        }
    }

    Result<Logger> LogContext::create_logger(
        std::string_view component,
        const LoggerOptions& options
    )
    {
        if (!valid_identifier(component) ||
            !valid_logger_options(options))
        {
            return std::unexpected(
                std::make_error_code(
                    std::errc::invalid_argument
                )
            );
        }

        if (!state_->accepting.load(
                std::memory_order_acquire))
        {
            return std::unexpected(
                std::make_error_code(
                    std::errc::operation_canceled
                )
            );
        }

        try
        {
            std::unique_lock lock(state_->gate);

            if (!state_->accepting.load(
                    std::memory_order_acquire))
            {
                return std::unexpected(
                    std::make_error_code(
                        std::errc::operation_canceled
                    )
                );
            }

            for (const auto& existing : state_->loggers)
            {
                if (existing->name == component)
                {
                    return std::unexpected(
                        std::make_error_code(
                            std::errc::invalid_argument
                        )
                    );
                }
            }

            if (state_->loggers.size() >=
                state_->options.max_loggers)
            {
                return std::unexpected(
                    std::make_error_code(
                        std::errc::no_buffer_space
                    )
                );
            }

            auto logger =
                std::make_shared<LoggerState>(
                    component,
                    options
                );

            if (state_->options.mode ==
                LogMode::asynchronous)
            {
                logger->backend =
                    std::make_shared<spdlog::async_logger>(
                        logger->name,
                        state_->sinks.begin(),
                        state_->sinks.end(),
                        state_->pool,
                        to_spdlog_overflow(
                            state_->options.overflow
                        )
                    );
            }
            else
            {
                logger->backend =
                    std::make_shared<spdlog::logger>(
                        logger->name,
                        state_->sinks.begin(),
                        state_->sinks.end()
                    );
            }

            // Порог фильтрации принадлежит QXSLib.
            //
            // Backend не должен повторно отфильтровывать
            // сообщение из-за конкурентного изменения уровня
            // после принятия решения в producer.
            logger->backend->set_level(
                spdlog::level::trace
            );

            logger->backend->flush_on(
                to_spdlog_level(options.flush_on)
            );

            configure_error_handler(
                *logger->backend,
                logger->counters,
                state_->options.mode
            );

            // Публикуем только полностью созданный
            // и настроенный backend.
            state_->loggers.push_back(logger);

            return Logger(state_, std::move(logger));
        }
        catch (...)
        {
            return std::unexpected(
                current_exception_error()
            );
        }
    }

    LogContextStats LogContext::stats() const
    {
        std::shared_lock lock(state_->gate);

        return context_snapshot_locked(*state_);
    }

    LogContextStats LogContext::shutdown()
    {
        // ====================================================
        // 1. Закрываем admission.
        //
        // release/acquire используется для координации
        // состояния жизненного цикла.
        //
        // После этого новые producer-вызовы быстро
        // отклоняются, не пытаясь попасть в очередь.
        // ====================================================

        state_->accepting.store(
            false,
            std::memory_order_release
        );

        // ====================================================
        // 2. Ожидаем уже выполняющиеся вызовы.
        //
        // Unique lock будет получен только после освобождения
        // всех shared locks.
        //
        // Если producer блокируется из-за политики block,
        // shutdown также обязан дождаться его завершения.
        // ====================================================

        std::unique_lock lock(state_->gate);

        // Идемпотентность: повторное завершение возвращает
        // сохранённую статистику и не сбрасывает sinks заново.
        if (state_->closed)
        {
            return context_snapshot_locked(*state_);
        }

        // ====================================================
        // 3. Фиксируем потери и уничтожаем pool.
        //
        // Producer больше не может добавить сообщение.
        //
        // Деструктор thread_pool версии spdlog 1.15.3
        // добавляет terminate-команды через block policy,
        // а затем выполняет join каждого worker.
        //
        // Оставшиеся команды не вытесняются командами
        // завершения.
        //
        // При нескольких workers join ожидает также
        // завершения уже извлечённых сообщений.
        // ====================================================

        if (state_->pool)
        {
            state_->final_overrun =
                state_->pool->overrun_counter();

            state_->final_discarded =
                state_->pool->discard_counter();

            state_->pool.reset();
        }

        // ====================================================
        // 4. Непосредственный финальный flush каждого sink.
        //
        // Все принадлежащие контексту workers уже завершены.
        //
        // Нам не нужно помещать flush в уничтоженную очередь.
        //
        // При ошибке одного sink продолжаем обработку
        // остальных sinks.
        // ====================================================

        for (auto& sink : state_->sinks)
        {
            try
            {
                sink->flush();
            }
            catch (...)
            {
                ++state_->final_flush_errors;
            }
        }

        // ====================================================
        // 5. Освобождаем backend-логгеры.
        //
        // Состояния LoggerState сохраняются, чтобы внешние
        // handle могли вернуть rejected и итоговую статистику.
        // ====================================================

        for (auto& logger : state_->loggers)
        {
            logger->backend.reset();
        }

        state_->sinks.clear();

        state_->closed = true;

        return context_snapshot_locked(*state_);
    }
}
