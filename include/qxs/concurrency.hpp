#pragma once

#include <qxs/operation.hpp>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <future>
#include <memory>
#include <utility>

namespace qxs::concurrency
{
    using ops::Control;
    using Clock = Control::Clock;
    using Task = std::move_only_function<Result<void>(Control)>;
    enum class StopMode { drain, cancel };

    // started отличает отказ admission/deadline от исполнения прикладного
    // кода. Успешный результат не переписываем ошибкой позднего stop.
    struct Completion
    {
        bool started = false;
        std::error_code error{};
    };
    class Ticket final
    {
    public:
        Ticket(const Ticket&) = default;
        Ticket& operator=(const Ticket&) = default;
        Ticket(Ticket&&) noexcept = default;
        Ticket& operator=(Ticket&&) noexcept = default;
        [[nodiscard]] bool request_stop() const noexcept { return stop_.request_stop(); }
        [[nodiscard]] const std::shared_future<Completion>& future() const noexcept { return future_; }
    private:
        friend class Pool;
        Ticket(std::stop_source stop, std::shared_future<Completion> future) noexcept
            : stop_(std::move(stop)), future_(std::move(future)) {}
        std::stop_source stop_;
        std::shared_future<Completion> future_;
    };
    struct PoolOptions { std::size_t workers = 4, queue = 256; };
    struct PoolStatistics
    {
        std::size_t queued = 0, running = 0;
        std::uint64_t accepted = 0, rejected = 0, completed = 0, failed = 0;
        bool accepting = true;
    };
    // Задачи никогда не выполняются inline. Ограничение queue относится
    // только к ожидающим задачам. Передаваемый callable должен владеть
    // данными, необходимыми после выхода submit().
    // shutdown потокобезопасен; join/destructor только у владельца, не
    // внутри задачи. Деструктор ждёт кооперативного завершения workers.
    // stop_callback должен быть коротким, не ждать future этой задачи и
    // не вызывать join()/wait_idle(). shutdown(cancel) выполняет callbacks
    // синхронно на вызывающем потоке.
    class Pool final
    {
    public:
        [[nodiscard]] static Result<std::shared_ptr<Pool>> create(PoolOptions = {});
        ~Pool();
        Pool(const Pool&) = delete;
        Pool& operator=(const Pool&) = delete;
        [[nodiscard]] Result<Ticket> submit(Task, Control = {});
        void shutdown(StopMode = StopMode::drain) noexcept;
        [[nodiscard]] Result<void> wait_idle(Control = {});
        void join(); // сначала закрывает admission (drain), затем ждёт.
        [[nodiscard]] PoolStatistics statistics() const;
    private:
        struct Impl;
        explicit Pool(std::unique_ptr<Impl>) noexcept;
        std::unique_ptr<Impl> impl_;
    };

    enum class Cadence { fixed_delay, fixed_rate_skip };
    using ScheduledTask = std::function<Result<void>(Control)>;
    using ScheduleId = std::uint64_t;
    struct Schedule
    {
        Clock::time_point first = Clock::now();
        std::chrono::milliseconds period{0}; // 0 = one-shot.
        std::chrono::milliseconds timeout{30000}; // с admission в Pool.
        Cadence cadence = Cadence::fixed_rate_skip;
    };
    struct SchedulerOptions
    {
        std::size_t capacity = 256;
        std::chrono::milliseconds completion_poll{10};
    };
    struct SchedulerStatistics
    {
        std::size_t registered = 0, running = 0;
        std::uint64_t submitted = 0, rejected = 0, completed = 0, failed = 0, skipped = 0;
        bool accepting = true;
    };
    // Scheduler владеет ссылкой на Pool. Один экземпляр расписания никогда
    // не имеет двух принятых задач одновременно. Пропущенные ticks не
    // воспроизводятся пачкой. cancel() запрашивает stop уже принятой задачи.
    class Scheduler final
    {
    public:
        [[nodiscard]] static Result<std::unique_ptr<Scheduler>> create(
            std::shared_ptr<Pool>, SchedulerOptions = {});
        ~Scheduler();
        Scheduler(const Scheduler&) = delete;
        Scheduler& operator=(const Scheduler&) = delete;
        [[nodiscard]] Result<ScheduleId> add(Schedule, ScheduledTask);
        [[nodiscard]] Result<void> cancel(ScheduleId);
        void shutdown() noexcept; // прекращает расписание и запрашивает stop.
        void join(); // только управляющий поток; не ожидает tasks в Pool.
        [[nodiscard]] SchedulerStatistics statistics() const;
    private:
        struct Impl;
        explicit Scheduler(std::unique_ptr<Impl>) noexcept;
        std::unique_ptr<Impl> impl_;
    };
}
