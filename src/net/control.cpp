#include <qxs/net/control.hpp>

#include <algorithm>
#include <new>

namespace qxs::net
{
    namespace
    {
        constexpr std::uint32_t max_rate = 1000000;

        constexpr auto max_interval =
            std::chrono::hours(24);

        // Перевод монотонной отметки времени
        // в целое количество микросекунд.
        //
        // На целевой Linux/x86_64 steady_clock имеет
        // представление с более высокой точностью.
        std::int64_t micros(
            RateLimiter::Clock::time_point now
        ) noexcept
        {
            return std::chrono::duration_cast<
                std::chrono::microseconds
            >(now.time_since_epoch()).count();
        }

        // Целочисленное деление с округлением вверх.
        //
        // Не используем выражение (a + b - 1) / b,
        // потому что a + b может переполниться.
        constexpr std::uint64_t ceil_div(
            std::uint64_t a,
            std::uint64_t b
        ) noexcept
        {
            return
                a / b +
                static_cast<std::uint64_t>(a % b != 0);
        }
    }

    // ========================================================
    // Deadline.
    // ========================================================

    Result<Deadline> Deadline::after(
        std::chrono::milliseconds timeout
    ) noexcept
    {
        if (timeout < std::chrono::milliseconds::zero() ||
            timeout > max_interval)
        {
            return std::unexpected(
                std::make_error_code(
                    std::errc::invalid_argument
                )
            );
        }

        const auto now = Clock::now();

        const auto duration =
            std::chrono::duration_cast<Clock::duration>(
                timeout
            );

        // Проверяем сложение до его выполнения.
        //
        // Даже корректная duration может переполнить
        // представление time_point.
        if (now > Clock::time_point::max() - duration)
        {
            return std::unexpected(
                std::make_error_code(
                    std::errc::value_too_large
                )
            );
        }

        return Deadline(now + duration);
    }

    std::chrono::milliseconds
    Deadline::remaining() const noexcept
    {
        const auto now = Clock::now();

        // Округление вверх имеет практическую причину.
        //
        // Например, осталось 500 микросекунд.
        //
        // Обычный duration_cast<milliseconds> вернёт 0.
        //
        // В некоторых транспортных API нулевой timeout
        // означает отсутствие ограничения.
        //
        // Поэтому положительное оставшееся время
        // не превращаем в ноль.
        return
            now >= time_
                ? std::chrono::milliseconds::zero()
                : std::chrono::ceil<
                    std::chrono::milliseconds
                >(time_ - now);
    }

    Result<void> check_operation(
        Deadline deadline,
        std::stop_token stop
    ) noexcept
    {
        // Если одновременно наблюдаются отмена и истечение
        // дедлайна, отдаём приоритет явной отмене.
        if (stop.stop_requested())
        {
            return std::unexpected(
                std::make_error_code(
                    std::errc::operation_canceled
                )
            );
        }

        if (deadline.expired())
        {
            return std::unexpected(
                std::make_error_code(
                    std::errc::timed_out
                )
            );
        }

        return {};
    }

    // ========================================================
    // Backoff.
    // ========================================================

    Result<Backoff> Backoff::create(
        BackoffOptions options
    ) noexcept
    {
        if (
            options.initial <=
                std::chrono::milliseconds::zero() ||
            options.maximum < options.initial ||
            options.maximum > max_interval ||
            (options.jitter != Jitter::none &&
             options.jitter != Jitter::full &&
             options.jitter != Jitter::equal)
        )
        {
            return std::unexpected(
                std::make_error_code(
                    std::errc::invalid_argument
                )
            );
        }

        return Backoff(options);
    }

    std::chrono::milliseconds Backoff::ceiling(
        std::uint32_t failure_index
    ) const noexcept
    {
        auto value =
            options_.initial.count();

        const auto maximum =
            options_.maximum.count();

        // Даже UINT32_MAX не создаёт миллиарды итераций.
        //
        // Цикл завершается при достижении maximum.
        //
        // До потенциально опасного умножения
        // проверяем допустимость через деление.
        while (failure_index != 0 && value < maximum)
        {
            value =
                value > maximum / 2
                    ? maximum
                    : value * 2;

            --failure_index;
        }

        return std::chrono::milliseconds(value);
    }

    // ========================================================
    // RateLimiter.
    // ========================================================

    RateLimiter::RateLimiter(
        RateOptions options,
        Clock::time_point now
    ) noexcept
        : options_(options),
          scale_(
              static_cast<std::uint64_t>(
                  options.period.count()
              )
          ),
          balance_(
              options.start_full
                  ? options.burst * scale_
                  : 0
          ),
          last_us_(micros(now))
    {
    }

    Result<std::unique_ptr<RateLimiter>>
    RateLimiter::create(
        RateOptions options,
        Clock::time_point now
    )
    {
        if (
            options.tokens == 0 ||
            options.tokens > max_rate ||
            options.burst == 0 ||
            options.burst > max_rate ||
            options.period <=
                std::chrono::microseconds::zero() ||
            options.period > max_interval
        )
        {
            return std::unexpected(
                std::make_error_code(
                    std::errc::invalid_argument
                )
            );
        }

        // При установленных ограничениях произведение
        // burst * period_us помещается в uint64_t.
        const auto capacity =
            options.burst *
            static_cast<std::uint64_t>(
                options.period.count()
            );

        // Ограничиваем расчётное время полного пополнения
        // bucket двадцатью четырьмя часами.
        //
        // Это также позволяет безопасно использовать
        // retry_after с обычными монотонными таймерами.
        if (
            ceil_div(capacity, options.tokens) >
            static_cast<std::uint64_t>(
                std::chrono::duration_cast<
                    std::chrono::microseconds
                >(max_interval).count()
            )
        )
        {
            return std::unexpected(
                std::make_error_code(
                    std::errc::invalid_argument
                )
            );
        }

        try
        {
            return std::unique_ptr<RateLimiter>(
                new RateLimiter(options, now)
            );
        }
        catch (const std::bad_alloc&)
        {
            return std::unexpected(
                std::make_error_code(
                    std::errc::not_enough_memory
                )
            );
        }
    }

    Result<RateDecision> RateLimiter::try_acquire(
        std::uint32_t cost
    )
    {
        // Часы читаются внутри mutex.
        //
        // Конкурентные callers получают один согласованный
        // порядок пополнения и списания токенов.
        //
        // std::lock_guard автоматически освобождает
        // mutex при выходе из области видимости.
        std::lock_guard lock(mutex_);

        return acquire_locked(
            cost,
            Clock::now()
        );
    }

    Result<RateDecision> RateLimiter::try_acquire_at(
        std::uint32_t cost,
        Clock::time_point now
    )
    {
        std::lock_guard lock(mutex_);

        return acquire_locked(cost, now);
    }

    Result<RateDecision> RateLimiter::acquire_locked(
        std::uint32_t cost,
        Clock::time_point now
    ) noexcept
    {
        if (cost == 0 || cost > options_.burst)
        {
            return std::unexpected(
                std::make_error_code(
                    std::errc::invalid_argument
                )
            );
        }

        const auto current = micros(now);

        if (current > last_us_)
        {
            // Вычитание после преобразования к unsigned
            // исключает signed overflow даже при максимально
            // разнесённых тестовых точках.
            const auto elapsed =
                static_cast<std::uint64_t>(current) -
                static_cast<std::uint64_t>(last_us_);

            const auto capacity =
                options_.burst * scale_;

            const auto missing =
                capacity - balance_;

            const auto rate =
                static_cast<std::uint64_t>(
                    options_.tokens
                );

            // =================================================
            // Пополнение с насыщением.
            //
            // Если прошедшего времени достаточно
            // для полного заполнения bucket, устанавливаем
            // capacity непосредственно.
            //
            // Иначе elapsed * rate гарантированно меньше
            // missing, поэтому переполнения не будет.
            // =================================================

            balance_ =
                elapsed >= ceil_div(missing, rate)
                    ? capacity
                    : balance_ + elapsed * rate;

            last_us_ = current;
        }

        // Более ранняя тестовая отметка не откатывает часы.
        //
        // Повторная передача старого времени
        // не позволяет повторно получить токены.
        const auto required =
            cost * scale_;

        if (balance_ >= required)
        {
            balance_ -= required;

            return RateDecision
            {
                true,
                std::chrono::microseconds::zero()
            };
        }

        // Не списываем токены при отказе.
        //
        // Вычисляем минимальное дополнительное время,
        // необходимое для появления нужного количества.
        const auto wait =
            ceil_div(
                required - balance_,
                options_.tokens
            );

        return RateDecision
        {
            false,
            std::chrono::microseconds(
                static_cast<std::int64_t>(wait)
            )
        };
    }
}
