#pragma once

#include <chrono>
#include <cstdint>

namespace qxs::log_detail
{
    // ========================================================
    // Состояние одного временного окна.
    //
    // Здесь намеренно отсутствуют mutex и собственные часы.
    //
    // Синхронизацией управляет владелец RepeatWindow.
    // Текущее монотонное время передаётся явно.
    //
    // Такое разделение позволяет детерминированно проверять
    // граничные условия без реального ожидания.
    // ========================================================

    class RepeatWindow final
    {
    public:

        using Clock = std::chrono::steady_clock;

        using TimePoint = Clock::time_point;

        // Первое событие всегда допускается.
        //
        // Последующие события допускаются, когда с момента
        // предыдущего принятого вызова прошёл полный интервал.
        [[nodiscard]]
        bool should_suppress(
            TimePoint now,
            std::chrono::milliseconds interval
        ) const noexcept
        {
            return initialized_ &&
                now - last_submission_ < interval;
        }

        // Считаем события, подавленные текущим окном.
        //
        // Беззнаковые счётчики имеют определённую стандартом
        // арифметику по модулю 2^64.
        void note_suppressed() noexcept
        {
            ++pending_;
        }

        [[nodiscard]]
        std::uint64_t pending() const noexcept
        {
            return pending_;
        }

        // Фиксируем успешную передачу события backend.
        //
        // Для lossy async это не является подтверждением
        // доставки события. Окно регулирует попытки передачи,
        // а не подтверждённые операции записи.
        void commit(TimePoint now) noexcept
        {
            initialized_ = true;

            last_submission_ = now;

            pending_ = 0;
        }

    private:

        bool initialized_ = false;

        TimePoint last_submission_{};

        std::uint64_t pending_ = 0;
    };
}
