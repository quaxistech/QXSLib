#include <qxs/concurrency.hpp>
#include <algorithm>
#include <condition_variable>
#include <map>
#include <mutex>
#include <optional>
#include <thread>

namespace qxs::concurrency
{
    namespace
    {
        using namespace std::chrono;
        auto error(std::errc e) noexcept { return std::make_error_code(e); }
        void bump(std::uint64_t& n, std::uint64_t by = 1) noexcept { n += std::min(by, UINT64_MAX - n); }
        struct Entry
        {
            Schedule schedule;
            Clock::time_point next;
            std::shared_ptr<ScheduledTask> task;
            std::optional<Ticket> ticket;
        };
        // Входные даты ограничены годом от now, периоды — сутками.
        // Не создаём огромные очереди catch-up: сразу перескакиваем ticks.
        void advance(Entry& e, Clock::time_point now, std::uint64_t& skipped)
        {
            if (e.next > now) return;
            const auto count = (now - e.next) / e.schedule.period + 1;
            e.next += e.schedule.period * count;
            bump(skipped, static_cast<std::uint64_t>(count));
        }
    }
    struct Scheduler::Impl
    {
        Impl(std::shared_ptr<Pool> p, SchedulerOptions o) : pool(std::move(p)), options(o) {}
        std::shared_ptr<Pool> pool;
        SchedulerOptions options;
        mutable std::mutex mutex;
        std::condition_variable cv;
        std::map<ScheduleId, Entry> entries;
        std::thread thread;
        SchedulerStatistics stats;
        ScheduleId next_id = 1;

        void loop() noexcept
        {
            std::unique_lock lock(mutex);
            while (stats.accepting)
            {
                auto wake = Clock::time_point::max();
                // Обработка только готовых futures. Scheduler никогда не
                // ждёт выполнения прикладной задачи на своём потоке.
                bool removed = false;
                for (auto it = entries.begin(); it != entries.end(); ++it)
                {
                    auto& e = it->second;
                    const auto now = Clock::now();
                    const bool once = e.schedule.period.count() == 0;
                    if (e.ticket)
                    {
                        if (e.ticket->future().wait_for(milliseconds(0)) != std::future_status::ready)
                        {
                            wake = std::min(wake, now + options.completion_poll);
                            continue;
                        }
                        auto result = e.ticket->future().get();
                        e.ticket.reset(); --stats.running; bump(stats.completed);
                        if (result.error) bump(stats.failed);
                        if (!once)
                        {
                            if (e.schedule.cadence == Cadence::fixed_delay) e.next = now + e.schedule.period;
                            else advance(e, now, stats.skipped);
                        }
                        else
                        {
                            // Деструктор захваченных объектов пользователя —
                            // вне mutex. Он может обращаться к Scheduler.
                            auto node = entries.extract(it); --stats.registered;
                            lock.unlock(); node = {}; lock.lock(); removed = true; break;
                        }
                    }
                    if (e.next <= now)
                    {
                        // submit не вызывает задачу inline. Callback удерживает
                        // shared_ptr до фактического завершения в worker.
                        Result<Ticket> result = std::unexpected(error(std::errc::not_enough_memory));
                        try
                        {
                            result = pool->submit([task = e.task](Control c){ return (*task)(c); },
                                {now + e.schedule.timeout, {}});
                        }
                        catch (...) { /* не теряем scheduler при отказе allocation */ }
                        if (result)
                        {
                            e.ticket.emplace(std::move(*result)); ++stats.running; bump(stats.submitted);
                            wake = std::min(wake, now + options.completion_poll);
                        }
                        else bump(stats.rejected);
                        if (!once)
                        {
                            if (e.schedule.cadence == Cadence::fixed_delay) e.next = now + e.schedule.period;
                            else { e.next += e.schedule.period; advance(e, now, stats.skipped); }
                        }
                        else if (!result)
                        {
                            auto node = entries.extract(it); --stats.registered;
                            lock.unlock(); node = {}; lock.lock(); removed = true; break;
                        }
                    }
                    if (!e.ticket) wake = std::min(wake, e.next);
                }
                if (removed || !stats.accepting) continue;
                if (wake == Clock::time_point::max()) cv.wait(lock);
                else cv.wait_until(lock, wake);
            }
        }
    };
    Scheduler::Scheduler(std::unique_ptr<Impl> p) noexcept : impl_(std::move(p)) {}
    Result<std::unique_ptr<Scheduler>> Scheduler::create(std::shared_ptr<Pool> pool, SchedulerOptions options)
    {
        if (!pool || options.capacity == 0 || options.capacity > 65536 ||
            options.completion_poll < milliseconds(1) || options.completion_poll > seconds(1))
            return std::unexpected(error(std::errc::invalid_argument));
        try
        {
            auto s = std::unique_ptr<Scheduler>(new Scheduler(std::make_unique<Impl>(std::move(pool), options)));
            s->impl_->thread = std::thread([p = s->impl_.get()]{ p->loop(); });
            return s;
        }
        catch (const std::system_error& e) { return std::unexpected(e.code()); }
        catch (const std::bad_alloc&) { return std::unexpected(error(std::errc::not_enough_memory)); }
    }
    Scheduler::~Scheduler() { shutdown(); join(); }
    Result<ScheduleId> Scheduler::add(Schedule schedule, ScheduledTask task)
    {
        const auto now = Clock::now();
        if (!task || schedule.first < now - days(365) || schedule.first > now + days(365) ||
            schedule.period < milliseconds(0) || schedule.period > hours(24) ||
            schedule.timeout < milliseconds(1) || schedule.timeout > hours(24) ||
            (schedule.cadence != Cadence::fixed_delay && schedule.cadence != Cadence::fixed_rate_skip))
            return std::unexpected(error(std::errc::invalid_argument));
        try
        {
            auto owned = std::make_shared<ScheduledTask>(std::move(task));
            std::lock_guard lock(impl_->mutex);
            if (!impl_->stats.accepting) return std::unexpected(error(std::errc::operation_canceled));
            if (impl_->entries.size() >= impl_->options.capacity) return std::unexpected(error(std::errc::no_buffer_space));
            if (impl_->next_id == UINT64_MAX) return std::unexpected(error(std::errc::value_too_large));
            const auto id = impl_->next_id++;
            impl_->entries.emplace(id, Entry{schedule, schedule.first, owned, {}});
            ++impl_->stats.registered; impl_->cv.notify_one(); return id;
        }
        catch (const std::bad_alloc&) { return std::unexpected(error(std::errc::not_enough_memory)); }
    }
    Result<void> Scheduler::cancel(ScheduleId id)
    {
        // Удаление id необратимо; future принятой задачи остаётся в Pool.
        decltype(impl_->entries)::node_type node;
        {
            std::lock_guard lock(impl_->mutex);
            node = impl_->entries.extract(id);
            if (!node) return std::unexpected(error(std::errc::no_such_file_or_directory));
            --impl_->stats.registered;
            if (node.mapped().ticket) --impl_->stats.running;
        }
        impl_->cv.notify_one();
        if (auto& ticket = node.mapped().ticket; ticket) (void)ticket->request_stop();
        return {};
    }
    void Scheduler::shutdown() noexcept
    {
        decltype(impl_->entries) entries;
        {
            std::lock_guard lock(impl_->mutex);
            impl_->stats.accepting = false;
            entries.swap(impl_->entries); impl_->stats.registered = 0; impl_->stats.running = 0;
        }
        impl_->cv.notify_all();
        for (auto& [id, e] : entries) if (e.ticket) (void)e.ticket->request_stop();
    }
    void Scheduler::join() { shutdown(); if (impl_->thread.joinable()) impl_->thread.join(); }
    SchedulerStatistics Scheduler::statistics() const { std::lock_guard lock(impl_->mutex); return impl_->stats; }
}
