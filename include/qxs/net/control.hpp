#pragma once

#include <qxs/result.hpp>

#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <random>
#include <stop_token>

namespace qxs::net
{
    // ========================================================
    // Абсолютный монотонный дедлайн операции.
    //
    // Передаётся по значению между:
    //
    // DNS -> TCP connect -> TLS handshake -> read/write.
    //
    // Дедлайн не перезапускается на каждой стадии.
    // ========================================================

    class Deadline final
    {
    public:

        using Clock = std::chrono::steady_clock;

        [[nodiscard]]
        static Result<Deadline> after(
            std::chrono::milliseconds timeout
        ) noexcept;

        [[nodiscard]]
        Clock::time_point time_point() const noexcept
        {
            return time_;
        }

        [[nodiscard]]
        bool expired() const noexcept
        {
            return Clock::now() >= time_;
        }

        [[nodiscard]]
        std::chrono::milliseconds remaining() const noexcept;

    private:

        explicit Deadline(
            Clock::time_point time
        ) noexcept
            : time_(time)
        {
        }

        Clock::time_point time_;
    };

    // ========================================================
    // Проверка состояния сетевой операции.
    //
    // std::stop_token — стандартный механизм кооперативной
    // отмены C++20, доступный в C++23.
    //
    // Сам token не владеет потоком и не прерывает I/O.
    //
    // Конкретный транспорт должен связать его со своим
    // механизмом отмены операций.
    // ========================================================

    [[nodiscard]]
    Result<void> check_operation(
        Deadline deadline,
        std::stop_token stop = {}
    ) noexcept;

    // ========================================================
    // Backoff и jitter.
    // ========================================================

    enum class Jitter
    {
        // Фиксированная экспоненциальная задержка.
        none,

        // Случайная задержка от нуля до текущего предела.
        full,

        // Случайная задержка от половины текущего
        // предела до самого предела.
        equal
    };

    struct BackoffOptions
    {
        std::chrono::milliseconds initial{250};

        std::chrono::milliseconds maximum{30000};

        Jitter jitter = Jitter::full;
    };

    class Backoff final
    {
    public:

        [[nodiscard]]
        static Result<Backoff> create(
            BackoffOptions options = {}
        ) noexcept;

        // failure_index = 0 — первая задержка.
        //
        // Вычисление с насыщением при достижении maximum.
        [[nodiscard]]
        std::chrono::milliseconds ceiling(
            std::uint32_t failure_index
        ) const noexcept;

        // ====================================================
        // Стандартный concept uniform_random_bit_generator.
        //
        // Требует, чтобы Generator удовлетворял контракту
        // генератора случайных битов.
        //
        // Неподходящий тип будет отклонён компилятором.
        //
        // Генератор принадлежит вызывающему потоку.
        //
        // Для нескольких конкурентных потоков нужен
        // отдельный RNG на поток либо внешняя синхронизация.
        // ====================================================

        template <std::uniform_random_bit_generator Generator>
        [[nodiscard]]
        std::chrono::milliseconds delay(
            std::uint32_t failure_index,
            Generator& rng
        ) const
        {
            const auto upper =
                ceiling(failure_index);

            if (options_.jitter == Jitter::none)
            {
                return upper;
            }

            using Rep =
                std::chrono::milliseconds::rep;

            const Rep low =
                options_.jitter == Jitter::equal
                    ? upper.count() / 2
                    : 0;

            // Используем готовое стандартное распределение.
            //
            // Не применяем rng() % range:
            // это могло бы создавать modulo bias.
            std::uniform_int_distribution<Rep>
                distribution(low, upper.count());

            return std::chrono::milliseconds(
                distribution(rng)
            );
        }

    private:

        explicit Backoff(
            BackoffOptions options
        ) noexcept
            : options_(options)
        {
        }

        BackoffOptions options_;
    };

    // ========================================================
    // Настройки token bucket.
    //
    // Частота задаётся парой tokens / period.
    //
    // Это позволяет выразить:
    //
    // 20 requests / second;
    // 100 requests / minute;
    // 1 request / minute;
    // 5 requests / 200 milliseconds.
    //
    // Целочисленная арифметика не требует double.
    // ========================================================

    struct RateOptions
    {
        std::uint32_t tokens = 10;

        std::chrono::microseconds period{1000000};

        std::uint32_t burst = 10;

        bool start_full = true;
    };

    struct RateDecision
    {
        bool allowed = false;

        // При отказе показывает ближайший расчётный интервал.
        //
        // Это не резервирование будущего слота
        // и не гарантия успешной повторной попытки.
        std::chrono::microseconds retry_after{0};
    };

    // ========================================================
    // Потокобезопасный token bucket.
    //
    // Поддерживает взвешенную стоимость запросов.
    //
    // Не блокирует поток в ожидании появления токенов.
    // Не запускает собственные таймеры.
    // Не создаёт очередь ожидающих запросов.
    //
    // Время ожидания возвращается вызывающему scheduler.
    // ========================================================

    class RateLimiter final
    {
    public:

        using Clock = std::chrono::steady_clock;

        [[nodiscard]]
        static Result<std::unique_ptr<RateLimiter>> create(
            RateOptions options = {},
            Clock::time_point now = Clock::now()
        );

        RateLimiter(const RateLimiter&) = delete;

        RateLimiter& operator=(const RateLimiter&) = delete;

        [[nodiscard]]
        Result<RateDecision> try_acquire(
            std::uint32_t cost = 1
        );

        // Явная передача времени позволяет детерминированно
        // проверять граничные условия без sleep.
        //
        // Только для доверенного кода.
        //
        // Передача искусственного будущего timestamp
        // может искусственно пополнить bucket.
        //
        // В обычном production-пути используй try_acquire().
        [[nodiscard]]
        Result<RateDecision> try_acquire_at(
            std::uint32_t cost,
            Clock::time_point now
        );

    private:

        RateLimiter(
            RateOptions options,
            Clock::time_point now
        ) noexcept;

        [[nodiscard]]
        Result<RateDecision> acquire_locked(
            std::uint32_t cost,
            Clock::time_point now
        ) noexcept;

        const RateOptions options_;

        // Масштаб равен period в микросекундах.
        //
        // Один целый токен представлен scale_ единицами.
        const std::uint64_t scale_;

        std::mutex mutex_;

        std::uint64_t balance_;

        std::int64_t last_us_;
    };
}
