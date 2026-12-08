#include <qxs/log.hpp>

#include "../../src/log/repeat_window.hpp"

#include <spdlog/async.h>
#include <spdlog/sinks/base_sink.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <ctime>
#include <future>
#include <iostream>
#include <latch>
#include <limits>
#include <memory>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace
{
    using namespace std::chrono_literals;

    // ========================================================
    // Проверки не зависят от NDEBUG.
    //
    // assert в Release может быть отключён.
    // Здесь ошибки всегда приводят к ненулевому коду выхода.
    //
    // _Exit используется только в тестовом приложении:
    // при ошибке в конкурентном сценарии немедленное
    // завершение не позволяет зависнуть на деструкторах
    // ещё заблокированных тестовых workers.
    // ========================================================

    void check(
        bool condition,
        std::string_view description
    )
    {
        if (!condition)
        {
            std::cerr
                << "FAILED: "
                << description
                << '\n'
                << std::flush;

            std::_Exit(EXIT_FAILURE);
        }
    }

    struct Record
    {
        std::string line;

        spdlog::log_clock::time_point timestamp;
    };

    // ========================================================
    // Управляемый потокобезопасный тестовый sink.
    //
    // Используем штатный spdlog::sinks::base_sink.
    // Он самостоятельно защищает sink_it_ и flush_ mutex.
    //
    // При необходимости первое сообщение удерживается
    // специальным барьером, чтобы producer мог заполнить
    // ограниченную очередь детерминированно.
    // ========================================================

    class CaptureSink final
        : public spdlog::sinks::base_sink<std::mutex>
    {
    public:

        explicit CaptureSink(bool hold_first = false)
            : hold_first_(hold_first)
        {
        }

        void wait_for_first()
        {
            entered_.wait();
        }

        void release_first()
        {
            release_.count_down();
        }

        // records читается только после завершения workers
        // либо при отсутствии параллельных операций.
        std::vector<Record> records;

        std::atomic<std::uint64_t> flushes{0};

    protected:

        void sink_it_(
            const spdlog::details::log_msg& message
        ) override
        {
            if (hold_first_ && first_)
            {
                first_ = false;

                entered_.count_down();

                release_.wait();
            }

            spdlog::memory_buf_t formatted;

            formatter_->format(message, formatted);

            records.push_back(
                Record
                {
                    std::string(
                        formatted.data(),
                        formatted.size()
                    ),
                    message.time
                }
            );
        }

        void flush_() override
        {
            flushes.fetch_add(
                1,
                std::memory_order_relaxed
            );
        }

    private:

        const bool hold_first_;

        bool first_ = true;

        std::latch entered_{1};

        std::latch release_{1};
    };

    // ========================================================
    // Sink, намеренно генерирующий ошибки.
    //
    // Проверяем, что ошибки доходят до счётчиков,
    // а текст исключения не записывается в журнал.
    // ========================================================

    class FailingSink final
        : public spdlog::sinks::base_sink<std::mutex>
    {
    protected:

        void sink_it_(
            const spdlog::details::log_msg&
        ) override
        {
            throw std::runtime_error(
                "TEST_PRIVATE_EXCEPTION_SENTINEL"
            );
        }

        void flush_() override
        {
            throw std::runtime_error(
                "TEST_PRIVATE_FLUSH_SENTINEL"
            );
        }
    };

    [[nodiscard]]
    std::unique_ptr<qxs::LogContext> make_context(
        qxs::LogOptions options,
        const spdlog::sink_ptr& sink
    )
    {
        auto result = qxs::LogContext::create(
            options,
            {sink}
        );

        check(
            result.has_value(),
            "context creation"
        );

        return std::move(*result);
    }

    [[nodiscard]]
    qxs::Logger make_logger(
        qxs::LogContext& context,
        std::string_view name,
        const qxs::LoggerOptions& options = {}
    )
    {
        auto result = context.create_logger(name, options);

        check(
            result.has_value(),
            "logger creation"
        );

        return *result;
    }

    [[nodiscard]]
    qxs::LoggerOptions no_auto_flush()
    {
        qxs::LoggerOptions options;

        options.flush_on = qxs::LogLevel::off;

        return options;
    }

    [[nodiscard]]
    bool contains_event(
        const std::vector<Record>& records,
        std::string_view event
    )
    {
        const std::string token =
            " event=" + std::string(event) + " ";

        return std::ranges::any_of(
            records,
            [&token](const Record& record)
            {
                return record.line.contains(token);
            }
        );
    }

    void check_utc(const Record& record)
    {
        // Независимое вычисление календарного времени UTC.
        //
        // floor удаляет дробную часть секунды без изменения
        // временной зоны.
        const auto seconds =
            std::chrono::floor<std::chrono::seconds>(
                record.timestamp
            );

        const auto raw =
            spdlog::log_clock::to_time_t(seconds);

        std::tm utc{};

        check(
            ::gmtime_r(&raw, &utc) != nullptr,
            "gmtime_r"
        );

        std::array<char, 32> expected{};

        const auto length = std::strftime(
            expected.data(),
            expected.size(),
            "%Y-%m-%dT%H:%M:%S",
            &utc
        );

        check(length == 19, "UTC prefix length");

        const std::string prefix =
            "ts=" + std::string(expected.data(), length) + ".";

        check(
            record.line.starts_with(prefix),
            "UTC timestamp prefix"
        );

        const auto offset = prefix.size();

        check(
            record.line.size() > offset + 6,
            "UTC fractional timestamp length"
        );

        for (std::size_t index = 0; index < 6; ++index)
        {
            const char digit = record.line[offset + index];

            check(
                digit >= '0' && digit <= '9',
                "UTC microsecond digit"
            );
        }

        check(
            record.line[offset + 6] == 'Z',
            "UTC Z suffix"
        );

        const auto microseconds =
            std::chrono::duration_cast<
                std::chrono::microseconds
            >(record.timestamp - seconds).count();

        const auto actual_microseconds = std::stoll(
            record.line.substr(offset, 6)
        );

        check(
            actual_microseconds == microseconds,
            "UTC microsecond value"
        );
    }

    // ========================================================
    // Проверка недопустимых конфигураций.
    // ========================================================

    void test_invalid_configuration()
    {
        qxs::LogOptions options;

        options.queue_capacity = 0;

        check(
            !qxs::LogContext::create(options),
            "zero queue capacity"
        );

        options = {};

        options.workers = 0;

        check(
            !qxs::LogContext::create(options),
            "zero workers"
        );

        options.workers = 9;

        check(
            !qxs::LogContext::create(options),
            "too many workers"
        );

        options = {};

        options.queue_capacity = 65536;
        options.max_payload_bytes = 16384;

        check(
            !qxs::LogContext::create(options),
            "queue payload budget"
        );

        options = {};

        options.max_payload_bytes = 0;

        check(
            !qxs::LogContext::create(options),
            "zero payload limit"
        );

        options = {};

        options.max_loggers = 0;

        check(
            !qxs::LogContext::create(options),
            "zero logger limit"
        );

        options = {};

        options.mode = static_cast<qxs::LogMode>(255);

        check(
            !qxs::LogContext::create(options),
            "invalid mode enum"
        );

        options = {};

        options.overflow =
            static_cast<qxs::LogOverflow>(255);

        check(
            !qxs::LogContext::create(options),
            "invalid overflow enum"
        );

        options = {};

        options.mode = qxs::LogMode::synchronous;

        check(
            !qxs::LogContext::create(
                options,
                {spdlog::sink_ptr{}}
            ),
            "null sink"
        );

        auto sink = std::make_shared<CaptureSink>();

        check(
            !qxs::LogContext::create(
                options,
                {sink, sink}
            ),
            "duplicate sink"
        );

        options.max_loggers = 1;

        auto context = make_context(options, sink);

        check(
            !context->create_logger("invalid component"),
            "invalid component name"
        );

        qxs::LoggerOptions logger_options;

        logger_options.repeat_windows = {0ms};

        check(
            !context->create_logger(
                "invalid.repeat",
                logger_options
            ),
            "zero repeat interval"
        );

        logger_options.repeat_windows = {25h};

        check(
            !context->create_logger(
                "invalid.repeat",
                logger_options
            ),
            "too long repeat interval"
        );

        logger_options.repeat_windows.assign(65, 1s);

        check(
            !context->create_logger(
                "invalid.repeat",
                logger_options
            ),
            "too many repeat groups"
        );

        auto logger = make_logger(*context, "first");

        check(
            !context->create_logger("first"),
            "duplicate logger name"
        );

        check(
            !context->create_logger("second"),
            "logger count limit"
        );

        check(
            !logger.set_level(
                static_cast<qxs::LogLevel>(255)
            ),
            "invalid runtime level"
        );

        static_cast<void>(context->shutdown());
    }

    // ========================================================
    // Sync, структура, безопасность, уровни и лимиты.
    // ========================================================

    void test_synchronous_and_security()
    {
        qxs::LogOptions options;

        options.mode = qxs::LogMode::synchronous;

        auto sink = std::make_shared<CaptureSink>();

        auto context = make_context(options, sink);

        auto logger_options = no_auto_flush();

        logger_options.include_source = true;

        auto logger = make_logger(
            *context,
            "sync.test",
            logger_options
        );

        check(
            !logger.should_log(qxs::LogLevel::debug),
            "early debug filtering"
        );

        check(
            logger.log(
                qxs::LogLevel::debug,
                "invalid event",
                qxs::PublicText{"filtered"}
            ) == qxs::LogStatus::filtered,
            "filtered event must not be serialized"
        );

        check(
            logger.set_level(
                qxs::LogLevel::trace
            ).has_value(),
            "runtime trace level"
        );

        check(
            logger.log(
                qxs::LogLevel::trace,
                "trace.event",
                qxs::PublicText{"trace"}
            ) == qxs::LogStatus::submitted,
            "trace event"
        );

        std::string unsafe_text =
            "line\nnext\r";

        unsafe_text.push_back('\0');

        unsafe_text.push_back('\x1B');

        unsafe_text += "\"\\";

        // Добавляем два байта UTF-8.
        unsafe_text += "\xD0\xAF";

        check(
            logger.log(
                qxs::LogLevel::info,
                "security.event",
                qxs::PublicText{unsafe_text},
                {
                    {"authorization", qxs::Redacted{}},
                    {"enabled", true},

                    {
                        "signed_min",
                        std::numeric_limits<std::int64_t>::min()
                    },

                    {
                        "unsigned_max",
                        std::numeric_limits<std::uint64_t>::max()
                    }
                }
            ) == qxs::LogStatus::submitted,
            "structured security event"
        );

        check(
            logger.log(
                qxs::LogLevel::info,
                "duplicate.fields",
                qxs::PublicText{"invalid"},
                {
                    {"id", std::uint64_t{1}},
                    {"id", std::uint64_t{2}}
                }
            ) == qxs::LogStatus::invalid,
            "duplicate fields"
        );

        check(
            logger.log(
                qxs::LogLevel::info,
                "reserved.field",
                qxs::PublicText{"invalid"},
                {
                    {"level", qxs::PublicText{"fake"}}
                }
            ) == qxs::LogStatus::invalid,
            "reserved field"
        );

        check(
            logger.log(
                qxs::LogLevel::info,
                "invalid.field",
                qxs::PublicText{"invalid"},
                {
                    {"field\nname", true}
                }
            ) == qxs::LogStatus::invalid,
            "injected field name"
        );

        check(
            logger.log(
                qxs::LogLevel::info,
                "invalid event",
                qxs::PublicText{"invalid"}
            ) == qxs::LogStatus::invalid,
            "invalid event identifier"
        );

        check(
            logger.log(
                qxs::LogLevel::off,
                "off.event",
                qxs::PublicText{"invalid"}
            ) == qxs::LogStatus::invalid,
            "off cannot be an event level"
        );

        const std::string long_text(1025, 'x');

        check(
            logger.log(
                qxs::LogLevel::info,
                "oversized.text",
                qxs::PublicText{long_text}
            ) == qxs::LogStatus::invalid,
            "individual text limit"
        );

        const std::string expansion(1024, '\n');

        check(
            logger.log(
                qxs::LogLevel::info,
                "oversized.encoded",
                qxs::PublicText{expansion}
            ) == qxs::LogStatus::invalid,
            "encoded payload limit"
        );

        std::vector<qxs::LogField> fields;

        for (std::size_t index = 0; index < 17; ++index)
        {
            fields.push_back(
                {"field", std::uint64_t{index}}
            );
        }

        check(
            logger.log_fields(
                qxs::LogLevel::info,
                "too.many.fields",
                qxs::PublicText{"invalid"},
                fields
            ) == qxs::LogStatus::invalid,
            "field count limit"
        );

        check(
            logger.log(
                qxs::LogLevel::info,
                "invalid.repeat",
                qxs::PublicText{"invalid"},
                {},
                0
            ) == qxs::LogStatus::invalid,
            "unconfigured repeat group"
        );

        check(
            logger.set_level(
                qxs::LogLevel::off
            ).has_value(),
            "runtime off"
        );

        check(
            logger.log(
                qxs::LogLevel::critical,
                "filtered.critical",
                qxs::PublicText{"filtered"}
            ) == qxs::LogStatus::filtered,
            "off filters critical"
        );

        check(
            logger.flush() ==
                qxs::LogFlushStatus::completed,
            "synchronous flush"
        );

        const auto report = context->shutdown();

        check(report.closed, "sync shutdown");

        check(
            report.queue_capacity == 0 &&
            report.workers == 0,
            "sync context has no pool"
        );

        check(
            sink->records.size() == 2,
            "only expected events written"
        );

        const auto& record = sink->records.back();

        check_utc(record);

        check(
            record.line.contains("\\x0A") &&
            record.line.contains("\\x0D") &&
            record.line.contains("\\x00") &&
            record.line.contains("\\x1B"),
            "control byte escaping"
        );

        check(
            record.line.contains("\\\"") &&
            record.line.contains("\\\\"),
            "quote and backslash escaping"
        );

        check(
            record.line.contains("\\xD0\\xAF"),
            "UTF-8 byte escaping"
        );

        check(
            record.line.contains(
                "authorization=<redacted>"
            ),
            "redaction marker"
        );

        check(
            record.line.contains(
                "signed_min=-9223372036854775808"
            ),
            "signed integer precision"
        );

        check(
            record.line.contains(
                "unsigned_max=18446744073709551615"
            ),
            "unsigned integer precision"
        );

        check(
            record.line.contains(
                "source_file=\"log_test.cpp\""
            ),
            "source basename"
        );

        check(
            std::ranges::count(
                record.line,
                '\n'
            ) == 1,
            "single physical output line"
        );

        const auto stats = logger.stats();

        check(
            stats.submitted == 2 &&
            stats.filtered == 2 &&
            stats.invalid == 9,
            "synchronous event counters"
        );

        check(
            sink->flushes.load() == 2,
            "explicit and final flush"
        );
    }

    // ========================================================
    // Точный граничный размер сериализованного payload.
    // ========================================================

    void test_exact_payload_limit()
    {
        qxs::LogOptions options;

        options.mode = qxs::LogMode::synchronous;

        options.max_payload_bytes = 256;

        auto sink = std::make_shared<CaptureSink>();

        auto context = make_context(options, sink);

        auto logger = make_logger(*context, "boundary");

        // Формат:
        //
        // event=e message="<text>"
        //
        // Служебная часть payload занимает 18 байт.
        const std::string exact(238, 'a');

        const std::string excessive(239, 'a');

        check(
            logger.log(
                qxs::LogLevel::info,
                "e",
                qxs::PublicText{exact}
            ) == qxs::LogStatus::submitted,
            "exact payload size"
        );

        check(
            logger.log(
                qxs::LogLevel::info,
                "e",
                qxs::PublicText{excessive}
            ) == qxs::LogStatus::invalid,
            "payload size plus one"
        );

        static_cast<void>(context->shutdown());
    }

    // ========================================================
    // Реальное async-журналирование.
    //
    // Временные строки уничтожаются до обработки worker.
    // Timestamp сохраняется от producer.
    // ========================================================

    void test_async_lifetime_and_time()
    {
        qxs::LogOptions options;

        options.queue_capacity = 8;

        auto sink = std::make_shared<CaptureSink>(true);

        auto context = make_context(options, sink);

        auto logger = make_logger(
            *context,
            "async.lifetime",
            no_auto_flush()
        );

        check(
            logger.log(
                qxs::LogLevel::info,
                "first",
                qxs::PublicText{"hold worker"}
            ) == qxs::LogStatus::submitted,
            "first async event"
        );

        sink->wait_for_first();

        const auto before = spdlog::log_clock::now();

        {
            std::string event = "temporary.event";

            std::string text = "temporary message";

            std::string field_name = "request_id";

            std::string field_value = "request-42";

            check(
                logger.log(
                    qxs::LogLevel::info,
                    event,
                    qxs::PublicText{text},
                    {
                        {
                            field_name,
                            qxs::PublicText{field_value}
                        }
                    }
                ) == qxs::LogStatus::submitted,
                "temporary async values"
            );

            event.assign("changed.event");
            text.assign("changed message");
            field_name.assign("changed_field");
            field_value.assign("changed value");
        }

        const auto after = spdlog::log_clock::now();

        check(
            context->stats().queued == 1,
            "worker held and event queued"
        );

        sink->release_first();

        const auto report = context->shutdown();

        check(
            report.closed && report.queued == 0,
            "async drain"
        );

        check(
            sink->records.size() == 2,
            "both async events delivered"
        );

        const auto& record = sink->records[1];

        check(
            record.line.contains("event=temporary.event") &&
            record.line.contains("temporary message") &&
            record.line.contains("request_id=\"request-42\""),
            "async payload owns original bytes"
        );

        check(
            record.timestamp >= before &&
            record.timestamp <= after,
            "producer timestamp"
        );

        check_utc(record);

        check(
            report.overrun_oldest == 0 &&
            report.discarded_new == 0,
            "no unexpected queue loss"
        );
    }

    // ========================================================
    // Проверка обеих lossy overflow policies.
    // ========================================================

    void test_lossy_overflow(qxs::LogOverflow policy)
    {
        qxs::LogOptions options;

        options.queue_capacity = 2;

        options.workers = 1;

        options.overflow = policy;

        auto sink = std::make_shared<CaptureSink>(true);

        auto context = make_context(options, sink);

        auto logger = make_logger(
            *context,
            "overflow",
            no_auto_flush()
        );

        check(
            logger.log(
                qxs::LogLevel::info,
                "first",
                qxs::PublicText{"hold"}
            ) == qxs::LogStatus::submitted,
            "overflow first event"
        );

        sink->wait_for_first();

        for (const std::string_view event : {"a", "b", "c"})
        {
            check(
                logger.log(
                    qxs::LogLevel::info,
                    event,
                    qxs::PublicText{"queued"}
                ) == qxs::LogStatus::submitted,
                "lossy submission status"
            );
        }

        const auto live = context->stats();

        check(live.queued == 2, "queue remains bounded");

        if (policy == qxs::LogOverflow::discard_new)
        {
            check(
                live.discarded_new == 1 &&
                live.overrun_oldest == 0,
                "discard_new counter"
            );
        }
        else
        {
            check(
                live.overrun_oldest == 1 &&
                live.discarded_new == 0,
                "overrun_oldest counter"
            );
        }

        sink->release_first();

        const auto final = context->shutdown();

        check(
            sink->records.size() == 3,
            "lossy output count"
        );

        check(
            contains_event(sink->records, "first"),
            "in-flight record preserved"
        );

        if (policy == qxs::LogOverflow::discard_new)
        {
            check(
                contains_event(sink->records, "a") &&
                contains_event(sink->records, "b") &&
                !contains_event(sink->records, "c"),
                "discard_new preserves existing queue"
            );

            check(
                final.discarded_new == 1,
                "discard count preserved after shutdown"
            );
        }
        else
        {
            check(
                !contains_event(sink->records, "a") &&
                contains_event(sink->records, "b") &&
                contains_event(sink->records, "c"),
                "overrun preserves newest queued records"
            );

            check(
                final.overrun_oldest == 1,
                "overrun count preserved after shutdown"
            );
        }

        check(
            logger.stats().submitted == 4,
            "submitted is not delivered"
        );
    }

    // ========================================================
    // Реальная блокирующая политика.
    // ========================================================

    void test_blocking_overflow()
    {
        qxs::LogOptions options;

        options.queue_capacity = 1;

        options.overflow = qxs::LogOverflow::block;

        auto sink = std::make_shared<CaptureSink>(true);

        auto context = make_context(options, sink);

        auto logger = make_logger(
            *context,
            "blocking",
            no_auto_flush()
        );

        check(
            logger.log(
                qxs::LogLevel::info,
                "first",
                qxs::PublicText{"hold"}
            ) == qxs::LogStatus::submitted,
            "blocking first event"
        );

        sink->wait_for_first();

        check(
            logger.log(
                qxs::LogLevel::info,
                "second",
                qxs::PublicText{"fill queue"}
            ) == qxs::LogStatus::submitted,
            "blocking queue filled"
        );

        std::latch producer_started{1};

        std::promise<qxs::LogStatus> promise;

        auto future = promise.get_future();

        // std::jthread выполняет join при уничтожении.
        //
        // Ссылки здесь допустимы: все захваченные объекты
        // существуют до явного producer.join().
        std::jthread producer(
            [&]
            {
                producer_started.count_down();

                promise.set_value(
                    logger.log(
                        qxs::LogLevel::info,
                        "third",
                        qxs::PublicText{"wait for space"}
                    )
                );
            }
        );

        producer_started.wait();

        // Проверяем, что при удерживаемом worker и полной
        // очереди третий вызов не завершается.
        //
        // Это ограниченное ожидание результата future,
        // а не случайная задержка для заполнения очереди.
        check(
            future.wait_for(20ms) ==
                std::future_status::timeout,
            "blocking producer waits"
        );

        sink->release_first();

        check(
            future.wait_for(5s) ==
                std::future_status::ready,
            "blocking producer resumes"
        );

        check(
            future.get() == qxs::LogStatus::submitted,
            "blocking third event"
        );

        producer.join();

        const auto report = context->shutdown();

        check(
            report.discarded_new == 0 &&
            report.overrun_oldest == 0,
            "blocking policy no queue loss"
        );

        check(
            sink->records.size() == 3,
            "blocking records delivered"
        );

        check(
            sink->records[0].line.contains("event=first ") &&
            sink->records[1].line.contains("event=second ") &&
            sink->records[2].line.contains("event=third "),
            "single-worker FIFO order"
        );
    }

    // ========================================================
    // Явная async flush-команда также может потеряться.
    // ========================================================

    void test_async_flush_loss()
    {
        qxs::LogOptions options;

        options.queue_capacity = 1;

        options.overflow = qxs::LogOverflow::discard_new;

        auto sink = std::make_shared<CaptureSink>(true);

        auto context = make_context(options, sink);

        auto logger = make_logger(
            *context,
            "async.flush",
            no_auto_flush()
        );

        check(
            logger.log(
                qxs::LogLevel::info,
                "first",
                qxs::PublicText{"hold"}
            ) == qxs::LogStatus::submitted,
            "flush first event"
        );

        sink->wait_for_first();

        check(
            logger.log(
                qxs::LogLevel::info,
                "queued",
                qxs::PublicText{"fill queue"}
            ) == qxs::LogStatus::submitted,
            "flush queue filled"
        );

        check(
            logger.flush() ==
                qxs::LogFlushStatus::submitted,
            "async flush submission"
        );

        check(
            context->stats().discarded_new == 1,
            "flush command discarded"
        );

        check(
            sink->flushes.load() == 0,
            "async flush has not completed"
        );

        sink->release_first();

        const auto report = context->shutdown();

        check(
            report.final_flush_errors == 0,
            "final flush succeeded"
        );

        check(
            sink->flushes.load() == 1,
            "shutdown flush independent of lost command"
        );
    }

    // ========================================================
    // Автоматический flush_on.
    // ========================================================

    void test_automatic_flush()
    {
        qxs::LogOptions options;

        options.overflow = qxs::LogOverflow::block;

        auto sink = std::make_shared<CaptureSink>();

        auto context = make_context(options, sink);

        auto logger = make_logger(*context, "auto.flush");

        check(
            logger.log(
                qxs::LogLevel::info,
                "normal",
                qxs::PublicText{"no automatic flush"}
            ) == qxs::LogStatus::submitted,
            "normal async event"
        );

        check(
            logger.log(
                qxs::LogLevel::error,
                "failure",
                qxs::PublicText{"automatic flush"}
            ) == qxs::LogStatus::submitted,
            "error async event"
        );

        static_cast<void>(context->shutdown());

        check(
            sink->flushes.load() == 2,
            "one backend auto flush and one final flush"
        );
    }

    // ========================================================
    // Детерминированные временные границы RepeatWindow.
    // ========================================================

    void test_repeat_boundaries()
    {
        qxs::log_detail::RepeatWindow window;

        using Clock =
            qxs::log_detail::RepeatWindow::Clock;

        const Clock::time_point start{};

        check(
            !window.should_suppress(start, 1s),
            "first repeat event admitted"
        );

        window.commit(start);

        check(
            window.should_suppress(start + 999ms, 1s),
            "repeat interval minus one millisecond"
        );

        window.note_suppressed();
        window.note_suppressed();

        check(
            window.pending() == 2,
            "repeat pending count"
        );

        check(
            !window.should_suppress(start + 1s, 1s),
            "exact repeat boundary admitted"
        );

        window.commit(start + 1s);

        check(
            window.pending() == 0,
            "repeat pending reset"
        );

        check(
            window.should_suppress(start + 1500ms, 1s),
            "new repeat window"
        );
    }

    // ========================================================
    // Конкурентный доступ к одной группе повторов.
    // ========================================================

    void test_concurrent_repeats()
    {
        qxs::LogOptions options;

        options.overflow = qxs::LogOverflow::block;

        auto sink = std::make_shared<CaptureSink>();

        auto context = make_context(options, sink);

        auto logger_options = no_auto_flush();

        logger_options.repeat_windows = {24h, 24h};

        auto logger = make_logger(
            *context,
            "repeat.concurrent",
            logger_options
        );

        constexpr std::size_t producers = 4;
        constexpr std::size_t events_per_producer = 100;

        std::vector<std::jthread> threads;

        threads.reserve(producers);

        for (std::size_t index = 0;
             index < producers;
             ++index)
        {
            threads.emplace_back(
                [logger]
                {
                    for (std::size_t event = 0;
                         event < events_per_producer;
                         ++event)
                    {
                        const auto result = logger.log(
                            qxs::LogLevel::warn,
                            "repeat.warning",
                            qxs::PublicText{"same group"},
                            {},
                            0
                        );

                        check(
                            result ==
                                qxs::LogStatus::submitted ||
                            result ==
                                qxs::LogStatus::suppressed,
                            "concurrent repeat result"
                        );
                    }
                }
            );
        }

        // Уничтожение jthread выполняет join.
        threads.clear();

        check(
            logger.log(
                qxs::LogLevel::warn,
                "different.group",
                qxs::PublicText{"independent"},
                {},
                1
            ) == qxs::LogStatus::submitted,
            "independent repeat group"
        );

        const auto report = context->shutdown();

        const auto stats = logger.stats();

        check(
            stats.submitted == 2,
            "one event from each repeat group"
        );

        check(
            stats.suppressed == 399 &&
            stats.pending_suppressed == 399,
            "concurrent suppressed counts"
        );

        check(
            sink->records.size() == 2,
            "repeat output count"
        );

        check(
            sink->records[0].line.contains(
                "repeat_group=0 repeat_suppressed=0"
            ),
            "repeat metadata"
        );

        check(
            report.discarded_new == 0 &&
            report.overrun_oldest == 0,
            "repeat test no queue loss"
        );
    }

    // ========================================================
    // Общий пул и независимые контексты.
    // ========================================================

    void test_context_isolation()
    {
        // Получаем исходное глобальное состояние spdlog
        // для проверки отсутствия вмешательства QXSLib.
        const auto global_logger =
            spdlog::default_logger();

        const auto global_pool =
            spdlog::thread_pool();

        qxs::LogOptions options;

        options.overflow = qxs::LogOverflow::block;

        auto sink_a = std::make_shared<CaptureSink>();

        auto sink_b = std::make_shared<CaptureSink>();

        auto context_a = make_context(options, sink_a);

        auto context_b = make_context(options, sink_b);

        auto first = make_logger(
            *context_a,
            "isolation.first"
        );

        auto second = make_logger(
            *context_a,
            "isolation.second"
        );

        // Одинаковое имя допустимо в независимом контексте.
        auto independent = make_logger(
            *context_b,
            "isolation.first"
        );

        check(
            first.log(
                qxs::LogLevel::info,
                "a.first",
                qxs::PublicText{"context A"}
            ) == qxs::LogStatus::submitted,
            "shared pool first logger"
        );

        check(
            second.log(
                qxs::LogLevel::info,
                "a.second",
                qxs::PublicText{"context A"}
            ) == qxs::LogStatus::submitted,
            "shared pool second logger"
        );

        const auto report_a = context_a->shutdown();

        check(
            report_a.logger_count == 2,
            "shared pool logger count"
        );

        check(
            first.log(
                qxs::LogLevel::info,
                "after.shutdown",
                qxs::PublicText{"rejected"}
            ) == qxs::LogStatus::rejected,
            "closed context rejects log"
        );

        // Уничтожаем владельца, сохраняя handle Logger.
        context_a.reset();

        check(
            second.log(
                qxs::LogLevel::info,
                "after.destroy",
                qxs::PublicText{"rejected"}
            ) == qxs::LogStatus::rejected,
            "handle survives owner destruction"
        );

        check(
            independent.log(
                qxs::LogLevel::info,
                "b.first",
                qxs::PublicText{"context B"}
            ) == qxs::LogStatus::submitted,
            "independent context unaffected"
        );

        static_cast<void>(context_b->shutdown());

        check(
            sink_a->records.size() == 2 &&
            sink_b->records.size() == 1,
            "context sink isolation"
        );

        check(
            spdlog::default_logger() == global_logger,
            "global default logger unchanged"
        );

        check(
            spdlog::thread_pool() == global_pool,
            "global pool unchanged"
        );

        check(
            !spdlog::get("isolation.first"),
            "logger not globally registered"
        );
    }

    // ========================================================
    // Несколько producers и несколько workers.
    // ========================================================

    void test_multiple_workers()
    {
        qxs::LogOptions options;

        options.queue_capacity = 64;

        options.workers = 2;

        options.overflow = qxs::LogOverflow::block;

        auto sink = std::make_shared<CaptureSink>();

        auto context = make_context(options, sink);

        auto logger = make_logger(
            *context,
            "multiple.workers",
            no_auto_flush()
        );

        constexpr std::size_t producer_count = 4;

        constexpr std::size_t event_count = 100;

        std::vector<std::jthread> producers;

        producers.reserve(producer_count);

        for (std::size_t producer = 0;
             producer < producer_count;
             ++producer)
        {
            producers.emplace_back(
                [logger, producer]
                {
                    for (std::size_t event = 0;
                         event < event_count;
                         ++event)
                    {
                        const auto id =
                            producer * event_count + event;

                        check(
                            logger.log(
                                qxs::LogLevel::info,
                                "parallel.event",
                                qxs::PublicText{"parallel"},
                                {
                                    {
                                        "id",
                                        static_cast<
                                            std::uint64_t
                                        >(id)
                                    }
                                }
                            ) == qxs::LogStatus::submitted,
                            "parallel event"
                        );
                    }
                }
            );
        }

        producers.clear();

        const auto report = context->shutdown();

        check(
            sink->records.size() ==
                producer_count * event_count,
            "all parallel records delivered"
        );

        std::set<std::uint64_t> ids;

        for (const auto& record : sink->records)
        {
            const auto position =
                record.line.find(" id=");

            check(
                position != std::string::npos,
                "parallel event ID"
            );

            const auto id = std::stoull(
                record.line.substr(position + 4)
            );

            ids.insert(
                static_cast<std::uint64_t>(id)
            );
        }

        check(
            ids.size() == producer_count * event_count,
            "parallel IDs unique"
        );

        check(
            *ids.begin() == 0 &&
            *ids.rbegin() == 399,
            "parallel ID range"
        );

        check(
            report.discarded_new == 0 &&
            report.overrun_oldest == 0 &&
            report.backend_errors == 0,
            "parallel counters"
        );

        // Не проверяем глобальный порядок завершения
        // записей: при нескольких workers spdlog
        // его не гарантирует.
    }

    // ========================================================
    // Ошибки backend и final flush.
    // ========================================================

    void test_sink_errors(qxs::LogMode mode)
    {
        qxs::LogOptions options;

        options.mode = mode;

        options.overflow = qxs::LogOverflow::block;

        auto failing_sink =
            std::make_shared<FailingSink>();

        auto healthy_sink =
            std::make_shared<CaptureSink>();

        auto created = qxs::LogContext::create(
            options,
            {failing_sink, healthy_sink}
        );

        check(
            created.has_value(),
            "failing sink context"
        );

        auto context = std::move(*created);

        auto logger = make_logger(
            *context,
            "sink.errors",
            no_auto_flush()
        );

        const auto result = logger.log(
            qxs::LogLevel::info,
            "sink.failure",
            qxs::PublicText{"safe message"}
        );

        const auto flush_result = logger.flush();

        if (mode == qxs::LogMode::synchronous)
        {
            check(
                result == qxs::LogStatus::failed,
                "synchronous sink error status"
            );

            check(
                flush_result ==
                    qxs::LogFlushStatus::failed,
                "synchronous flush error status"
            );
        }
        else
        {
            check(
                result == qxs::LogStatus::submitted,
                "asynchronous submission before sink error"
            );

            check(
                flush_result ==
                    qxs::LogFlushStatus::submitted,
                "asynchronous flush submission"
            );
        }

        const auto report = context->shutdown();

        check(
            report.backend_errors == 2,
            "backend log and flush error count"
        );

        check(
            report.final_flush_errors == 1,
            "final flush failure counted"
        );

        check(
            healthy_sink->records.size() == 1,
            "healthy sink continues after failing sink"
        );

        check(
            healthy_sink->flushes.load() == 2,
            "healthy sink flushed"
        );

        check(
            !healthy_sink->records[0].line.contains(
                "TEST_PRIVATE"
            ),
            "private exception text not copied to logs"
        );
    }

    // ========================================================
    // Конкурентный shutdown с необработанной очередью.
    // ========================================================

    void test_concurrent_shutdown()
    {
        qxs::LogOptions options;

        options.queue_capacity = 2;

        options.overflow = qxs::LogOverflow::block;

        auto sink = std::make_shared<CaptureSink>(true);

        auto context = make_context(options, sink);

        auto logger = make_logger(
            *context,
            "shutdown",
            no_auto_flush()
        );

        check(
            logger.log(
                qxs::LogLevel::info,
                "first",
                qxs::PublicText{"hold worker"}
            ) == qxs::LogStatus::submitted,
            "shutdown first event"
        );

        sink->wait_for_first();

        check(
            logger.log(
                qxs::LogLevel::info,
                "pending",
                qxs::PublicText{"must drain"}
            ) == qxs::LogStatus::submitted,
            "shutdown pending event"
        );

        std::promise<qxs::LogContextStats> promise;

        auto future = promise.get_future();

        std::jthread closer(
            [&]
            {
                promise.set_value(
                    context->shutdown()
                );
            }
        );

        // Дожидаемся закрытия admission с ограниченным
        // временем ожидания теста.
        const auto deadline =
            std::chrono::steady_clock::now() + 5s;

        while (logger.should_log(qxs::LogLevel::info))
        {
            check(
                std::chrono::steady_clock::now() < deadline,
                "shutdown admission closed"
            );

            std::this_thread::yield();
        }

        check(
            logger.log(
                qxs::LogLevel::info,
                "rejected",
                qxs::PublicText{"must not enter queue"}
            ) == qxs::LogStatus::rejected,
            "concurrent shutdown rejects new event"
        );

        check(
            logger.flush() ==
                qxs::LogFlushStatus::rejected,
            "concurrent shutdown rejects flush"
        );

        check(
            future.wait_for(0ms) ==
                std::future_status::timeout,
            "shutdown waits for held worker"
        );

        sink->release_first();

        check(
            future.wait_for(5s) ==
                std::future_status::ready,
            "shutdown resumes"
        );

        const auto report = future.get();

        closer.join();

        check(
            report.closed &&
            !report.accepting &&
            report.queued == 0,
            "shutdown completed"
        );

        check(
            sink->records.size() == 2,
            "shutdown drained accepted records"
        );

        check(
            !logger.set_level(qxs::LogLevel::trace),
            "closed logger rejects level modification"
        );

        const auto flushes_before =
            sink->flushes.load();

        const auto second_shutdown =
            context->shutdown();

        check(
            second_shutdown.closed &&
            sink->flushes.load() == flushes_before,
            "shutdown idempotent"
        );

        check(
            !context->create_logger("after.shutdown"),
            "closed context rejects new loggers"
        );

        // Проверяем создание нового независимого контекста
        // после полного shutdown предыдущего.
        auto new_sink = std::make_shared<CaptureSink>();

        auto restarted = make_context(options, new_sink);

        auto new_logger = make_logger(
            *restarted,
            "restarted"
        );

        check(
            new_logger.log(
                qxs::LogLevel::info,
                "restart.event",
                qxs::PublicText{"restart"}
            ) == qxs::LogStatus::submitted,
            "new context after shutdown"
        );

        static_cast<void>(restarted->shutdown());

        check(
            new_sink->records.size() == 1,
            "restart output"
        );
    }

    // ========================================================
    // Runtime level при конкурентном журналировании.
    // ========================================================

    void test_concurrent_levels()
    {
        qxs::LogOptions options;

        options.overflow = qxs::LogOverflow::block;

        auto sink = std::make_shared<CaptureSink>();

        auto context = make_context(options, sink);

        auto logger = make_logger(
            *context,
            "runtime.levels",
            no_auto_flush()
        );

        std::jthread modifier(
            [logger]
            {
                for (std::size_t index = 0;
                     index < 1000;
                     ++index)
                {
                    const auto level =
                        index % 2 == 0
                            ? qxs::LogLevel::debug
                            : qxs::LogLevel::off;

                    check(
                        logger.set_level(level).has_value(),
                        "concurrent level modification"
                    );
                }
            }
        );

        std::jthread producer(
            [logger]
            {
                for (std::size_t index = 0;
                     index < 1000;
                     ++index)
                {
                    const auto result = logger.log(
                        qxs::LogLevel::debug,
                        "runtime.level",
                        qxs::PublicText{"concurrent"}
                    );

                    check(
                        result == qxs::LogStatus::submitted ||
                        result == qxs::LogStatus::filtered,
                        "concurrent level result"
                    );
                }
            }
        );

        producer.join();
        modifier.join();

        static_cast<void>(context->shutdown());

        const auto stats = logger.stats();

        check(
            stats.submitted + stats.filtered == 1000,
            "concurrent level accounting"
        );

        check(
            sink->records.size() == stats.submitted,
            "no double backend filtering"
        );
    }
}

int main()
{
    // Намеренно используем не UTC timezone.
    //
    // POSIX TZ UTC-11 обозначает локальное время UTC+11.
    // Журнал при этом должен оставаться в UTC.
    check(
        ::setenv("TZ", "UTC-11", 1) == 0,
        "test timezone"
    );

    ::tzset();

    test_invalid_configuration();

    test_synchronous_and_security();

    test_exact_payload_limit();

    test_async_lifetime_and_time();

    test_lossy_overflow(
        qxs::LogOverflow::discard_new
    );

    test_lossy_overflow(
        qxs::LogOverflow::overrun_oldest
    );

    test_blocking_overflow();

    test_async_flush_loss();

    test_automatic_flush();

    test_repeat_boundaries();

    test_concurrent_repeats();

    test_context_isolation();

    test_multiple_workers();

    test_sink_errors(
        qxs::LogMode::synchronous
    );

    test_sink_errors(
        qxs::LogMode::asynchronous
    );

    test_concurrent_shutdown();

    test_concurrent_levels();

    std::cout
        << "QXSLib logging tests passed\n";

    return EXIT_SUCCESS;
}
