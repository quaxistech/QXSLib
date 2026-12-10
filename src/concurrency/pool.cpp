#include <qxs/concurrency.hpp>
#include <array>
#include <condition_variable>
#include <deque>
#include <limits>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

namespace qxs::concurrency
{
    namespace
    {
        auto error(std::errc e) noexcept { return std::make_error_code(e); }
        void bump(std::uint64_t& n) noexcept { if (n != UINT64_MAX) ++n; }
        struct Work
        {
            Task task;
            Control control;
            std::stop_source stop;
            // Внешний token связан с локальным stop-state. Callback не
            // обращается к Pool и не захватывает mutex очереди.
            struct Relay { std::stop_source source; void operator()() const noexcept { (void)source.request_stop(); } };
            std::optional<std::stop_callback<Relay>> relay;
            std::promise<Completion> promise;
            Work(Task t, Control c) : task(std::move(t)), control(c)
            {
                relay.emplace(c.stop, Relay{stop});
                control.stop = stop.get_token();
            }
        };
    }
    struct Pool::Impl
    {
        explicit Impl(PoolOptions o) : options(o) { threads.reserve(o.workers); }
        PoolOptions options;
        mutable std::mutex mutex;
        std::condition_variable cv;
        std::deque<std::shared_ptr<Work>> queue;
        std::array<std::shared_ptr<Work>, 64> running{};
        std::vector<std::thread> threads;
        PoolStatistics stats;
        bool canceling = false;

        void finish(std::shared_ptr<Work> work, Completion result, std::size_t slot) noexcept
        {
            {
                std::lock_guard lock(mutex);
                if (slot < running.size()) { running[slot].reset(); --stats.running; }
                bump(stats.completed);
                if (result.error) bump(stats.failed);
            }
            // Будим потребителя лишь после публикации статистики.
            work->promise.set_value(result);
            cv.notify_all();
        }
        void loop(std::size_t slot) noexcept
        {
            for (;;)
            {
                std::shared_ptr<Work> work;
                {
                    std::unique_lock lock(mutex);
                    cv.wait(lock, [&]{ return !queue.empty() || !stats.accepting; });
                    if (queue.empty() || canceling) return;
                    work = std::move(queue.front()); queue.pop_front();
                    --stats.queued; ++stats.running; running[slot] = work;
                }
                Completion result;
                if (auto c = ops::check(work->control); !c) result.error = c.error();
                else
                {
                    result.started = true;
                    try { auto r = work->task(work->control); if (!r) result.error = r.error(); }
                    catch (const std::bad_alloc&) { result.error = error(std::errc::not_enough_memory); }
                    catch (...) { result.error = error(std::errc::io_error); }
                }
                finish(std::move(work), result, slot);
            }
        }
    };
    Pool::Pool(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
    Result<std::shared_ptr<Pool>> Pool::create(PoolOptions o)
    {
        if (o.workers == 0 || o.workers > 64 || o.queue == 0 || o.queue > 65536)
            return std::unexpected(error(std::errc::invalid_argument));
        try
        {
            auto pool = std::shared_ptr<Pool>(new Pool(std::make_unique<Impl>(o)));
            for (std::size_t i = 0; i < o.workers; ++i)
                pool->impl_->threads.emplace_back([p = pool->impl_.get(), i]{ p->loop(i); });
            return pool;
        }
        catch (const std::system_error& e) { return std::unexpected(e.code()); }
        catch (const std::bad_alloc&) { return std::unexpected(error(std::errc::not_enough_memory)); }
    }
    Pool::~Pool() { shutdown(StopMode::cancel); join(); }
    Result<Ticket> Pool::submit(Task task, Control control)
    {
        // Вне mutex создаём пользовательское состояние и регистрируем token.
        if (!task) return std::unexpected(error(std::errc::invalid_argument));
        try
        {
            auto work = std::make_shared<Work>(std::move(task), control);
            Ticket ticket(work->stop, work->promise.get_future().share());
            {
                std::lock_guard lock(impl_->mutex);
                auto reject = [&](std::error_code e) -> Result<Ticket> { bump(impl_->stats.rejected); return std::unexpected(e); };
                if (!impl_->stats.accepting) return reject(error(std::errc::operation_canceled));
                if (auto c = ops::check(work->control); !c) return reject(c.error());
                if (impl_->queue.size() >= impl_->options.queue) return reject(error(std::errc::no_buffer_space));
                impl_->queue.push_back(work);
                ++impl_->stats.queued; bump(impl_->stats.accepted);
            }
            impl_->cv.notify_one();
            return ticket;
        }
        catch (const std::bad_alloc&) { return std::unexpected(error(std::errc::not_enough_memory)); }
    }
    void Pool::shutdown(StopMode mode) noexcept
    {
        // std::deque default construction может выделять память. Для cancel
        // вынимаем pending по одному, чтобы shutdown не зависел от allocation.
        std::array<std::shared_ptr<Work>, 64> active{};
        {
            std::lock_guard lock(impl_->mutex);
            impl_->stats.accepting = false;
            if (mode == StopMode::cancel && !impl_->canceling)
            {
                impl_->canceling = true;
                active = impl_->running;
            }
        }
        impl_->cv.notify_all();
        if (mode == StopMode::cancel)
        {
            // request_stop вызывает callback синхронно: никогда под mutex.
            for (auto& work : active) if (work) (void)work->stop.request_stop();
            for (;;)
            {
                std::shared_ptr<Work> work;
                {
                    std::lock_guard lock(impl_->mutex);
                    if (impl_->queue.empty()) break;
                    work = std::move(impl_->queue.front()); impl_->queue.pop_front(); --impl_->stats.queued;
                }
                (void)work->stop.request_stop();
                impl_->finish(std::move(work), {false, error(std::errc::operation_canceled)}, active.size());
            }
        }
    }
    Result<void> Pool::wait_idle(Control control)
    {
        std::unique_lock lock(impl_->mutex);
        while (impl_->stats.queued != 0 || impl_->stats.running != 0)
        {
            if (auto c = ops::check(control); !c) return c;
            impl_->cv.wait_for(lock, std::chrono::milliseconds(10));
        }
        return {};
    }
    void Pool::join()
    {
        shutdown();
        for (auto& thread : impl_->threads) if (thread.joinable()) thread.join();
    }
    PoolStatistics Pool::statistics() const { std::lock_guard lock(impl_->mutex); return impl_->stats; }
}
