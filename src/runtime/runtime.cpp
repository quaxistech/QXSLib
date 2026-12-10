#include <qxs/runtime.hpp>
#include <algorithm>
#include <limits>

namespace qxs::runtime
{
    namespace
    {
        using namespace std::chrono;
        auto ec(std::errc e) noexcept { return std::make_error_code(e); }
        std::error_code call(concurrency::Task& task, Control control) noexcept
        {
            if (!task) return {};
            try { auto r = task(control); return r ? std::error_code{} : r.error(); }
            catch (const std::bad_alloc&) { return ec(std::errc::not_enough_memory); }
            catch (...) { return ec(std::errc::io_error); }
        }
        bool name(std::string_view s)
        {
            return !s.empty() && s.size() <= 96 && std::all_of(s.begin(), s.end(), [](char c){
                return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.';
            });
        }
    }
    struct Runtime::Impl
    {
        enum class State { constructed, starting, running, stopping, stopped };
        explicit Impl(Options o) : options(o) { hooks.reserve(o.hooks); failures.reserve(3 * o.hooks + 8); }
        const Options options;
        // Порядок полей гарантирует разрушение Scheduler до Pool при
        // частичной инициализации. Нормальный shutdown делает join явно.
        std::shared_ptr<concurrency::Pool> pool;
        std::unique_ptr<concurrency::Scheduler> scheduler;
        std::unique_ptr<metrics::Registry> metrics;
        std::unique_ptr<health::Registry> health;
        std::vector<Hook> hooks;
        std::vector<HookError> failures;
        State state = State::constructed;
        std::size_t attempted = 0;
        std::stop_source stop;
        void record(std::size_t i, Step step, std::error_code error) noexcept
        {
            if (error) failures.push_back({i, step, error}); // capacity заранее зарезервирована.
        }
        void phase(health::Phase p) noexcept
        {
            auto result = health->set_phase(p);
            if (!result) record(SIZE_MAX, Step::health, result.error());
        }
        Result<void> result() const noexcept
        {
            if (!failures.empty()) return std::unexpected(failures.front().error);
            return {};
        }
    };
    Runtime::Runtime(std::unique_ptr<Impl> p) noexcept : impl_(std::move(p)) {}
    Runtime::~Runtime()
    {
        if (impl_->state != Impl::State::stopped)
            (void)shutdown(concurrency::StopMode::cancel, {Control::Clock::now() + impl_->options.rollback_timeout, {}});
    }
    Result<std::unique_ptr<Runtime>> Runtime::create(Options o)
    {
        if (o.hooks == 0 || o.hooks > 1024 || o.rollback_timeout < milliseconds(1) || o.rollback_timeout > hours(24))
            return std::unexpected(ec(std::errc::invalid_argument));
        try
        {
            auto p = std::make_unique<Impl>(o);
            auto health = health::Registry::create(o.health_capacity); if (!health) return std::unexpected(health.error());
            auto metrics = metrics::Registry::create(o.metrics); if (!metrics) return std::unexpected(metrics.error());
            auto pool = concurrency::Pool::create(o.pool); if (!pool) return std::unexpected(pool.error());
            auto scheduler = concurrency::Scheduler::create(*pool, o.scheduler); if (!scheduler) return std::unexpected(scheduler.error());
            p->health = std::move(*health); p->metrics = std::move(*metrics);
            p->pool = std::move(*pool); p->scheduler = std::move(*scheduler);
            return std::unique_ptr<Runtime>(new Runtime(std::move(p)));
        }
        catch (const std::bad_alloc&) { return std::unexpected(ec(std::errc::not_enough_memory)); }
    }
    Result<void> Runtime::add(Hook hook)
    {
        if (impl_->state != Impl::State::constructed) return std::unexpected(ec(std::errc::operation_not_permitted));
        if (!name(hook.name) || !hook.start || !hook.stop) return std::unexpected(ec(std::errc::invalid_argument));
        if (std::any_of(impl_->hooks.begin(), impl_->hooks.end(), [&](const Hook& h){ return h.name == hook.name; }))
            return std::unexpected(ec(std::errc::file_exists));
        if (impl_->hooks.size() >= impl_->options.hooks) return std::unexpected(ec(std::errc::no_buffer_space));
        impl_->hooks.push_back(std::move(hook)); return {};
    }
    Result<void> Runtime::start(Control control)
    {
        if (impl_->state != Impl::State::constructed) return std::unexpected(ec(std::errc::operation_not_permitted));
        impl_->state = Impl::State::starting;
        // Пробрасываем внешний stop в единый startup token. Callback
        // синхронный; ни один lifecycle mutex не удерживается.
        std::stop_callback relay(control.stop, [s = impl_->stop]() noexcept { (void)s.request_stop(); });
        control.stop = impl_->stop.get_token();
        for (auto& hook : impl_->hooks)
        {
            if (auto check = ops::check(control); !check)
            {
                impl_->record(impl_->attempted, Step::startup, check.error()); break;
            }
            // Включаем даже частично запущенный hook в rollback. Его stop
            // должен терпеть неполную инициализацию и повторное cleanup.
            const auto index = impl_->attempted++;
            if (auto error = call(hook.start, control); error) { impl_->record(index, Step::startup, error); break; }
        }
        if (impl_->failures.empty())
        {
            if (auto check = ops::check(control); !check) impl_->record(SIZE_MAX, Step::startup, check.error());
            else impl_->phase(health::Phase::running);
        }
        if (impl_->failures.empty()) { impl_->state = Impl::State::running; return {}; }
        // Cleanup не получает уже отменённый startup token. Собственный
        // абсолютный rollback deadline — шанс освободить ресурсы.
        impl_->state = Impl::State::running;
        return shutdown(concurrency::StopMode::cancel, {Control::Clock::now() + impl_->options.rollback_timeout, {}});
    }
    Result<void> Runtime::shutdown(concurrency::StopMode mode, Control control)
    {
        if (impl_->state == Impl::State::stopped) return impl_->result();
        if (impl_->state == Impl::State::starting || impl_->state == Impl::State::stopping)
            return std::unexpected(ec(std::errc::operation_in_progress));
        impl_->state = Impl::State::stopping;
        impl_->phase(health::Phase::stopping);
        request_stop();
        impl_->scheduler->shutdown(); impl_->scheduler->join();
        for (std::size_t i = impl_->attempted; i > 0; --i)
            impl_->record(i - 1, Step::quiesce, call(impl_->hooks[i - 1].quiesce, control));
        impl_->pool->shutdown(mode);
        if (mode == concurrency::StopMode::drain)
        {
            if (auto idle = impl_->pool->wait_idle(control); !idle)
            {
                impl_->record(SIZE_MAX, Step::drain, idle.error());
                impl_->pool->shutdown(concurrency::StopMode::cancel);
            }
        }
        // Не обещаем hard timeout: при некооперативном callback join ждёт.
        impl_->pool->join();
        for (std::size_t i = impl_->attempted; i > 0; --i)
            impl_->record(i - 1, Step::cleanup, call(impl_->hooks[i - 1].stop, control));
        impl_->attempted = 0;
        impl_->phase(impl_->failures.empty() ? health::Phase::stopped : health::Phase::failed);
        impl_->state = Impl::State::stopped;
        return impl_->result();
    }
    void Runtime::request_stop() noexcept { (void)impl_->stop.request_stop(); }
    std::stop_token Runtime::token() const noexcept { return impl_->stop.get_token(); }
    concurrency::Pool& Runtime::pool() noexcept { return *impl_->pool; }
    concurrency::Scheduler& Runtime::scheduler() noexcept { return *impl_->scheduler; }
    metrics::Registry& Runtime::metrics() noexcept { return *impl_->metrics; }
    health::Registry& Runtime::health() noexcept { return *impl_->health; }
    const std::vector<HookError>& Runtime::errors() const noexcept { return impl_->failures; }
}
