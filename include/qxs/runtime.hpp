#pragma once

#include <qxs/concurrency.hpp>
#include <qxs/health.hpp>
#include <qxs/metrics.hpp>
#include <string>
#include <vector>

namespace qxs::runtime
{
    using ops::Control;
    enum class Step { startup, quiesce, drain, cleanup, health };
    struct HookError { std::size_t hook; Step step; std::error_code error; };
    struct Hook
    {
        std::string name;
        concurrency::Task start;
        concurrency::Task quiesce; // Необязательный, прекращает external admission.
        concurrency::Task stop;
    };
    struct Options
    {
        concurrency::PoolOptions pool{};
        concurrency::SchedulerOptions scheduler{};
        metrics::Options metrics{};
        std::size_t health_capacity = 128;
        std::size_t hooks = 64;
        std::chrono::milliseconds rollback_timeout{30000};
    };
    // Одноразовый runtime, не глобальный singleton. Сначала Signals (если
    // нужен), потом Runtime (создаёт workers). Не владеет чужим io_context.
    // add/start/shutdown/destructor: один управляющий поток, не из callback.
    // request_stop/token безопасны из других потоков; request_stop только
    // сигнализирует, владелец отдельно вызывает shutdown().
    class Runtime final
    {
    public:
        [[nodiscard]] static Result<std::unique_ptr<Runtime>> create(Options = {});
        ~Runtime();
        Runtime(const Runtime&) = delete;
        Runtime& operator=(const Runtime&) = delete;
        [[nodiscard]] Result<void> add(Hook);
        [[nodiscard]] Result<void> start(Control = {});
        // Порядок: readiness off -> scheduler stop -> reverse quiesce ->
        // pool drain/cancel + join -> reverse cleanup. При истечении deadline
        // drain эскалируется в cancel, но не убивает worker. Все cleanup
        // вызываются даже при истёкшем deadline; получают исходный Control.
        [[nodiscard]] Result<void> shutdown(concurrency::StopMode = concurrency::StopMode::drain, Control = {});
        void request_stop() noexcept;
        [[nodiscard]] std::stop_token token() const noexcept;
        [[nodiscard]] concurrency::Pool& pool() noexcept;
        [[nodiscard]] concurrency::Scheduler& scheduler() noexcept;
        [[nodiscard]] metrics::Registry& metrics() noexcept;
        // Phase этого Registry управляется Runtime; приложение только
        // регистрирует зависимости до start() и публикует report().
        [[nodiscard]] health::Registry& health() noexcept;
        [[nodiscard]] const std::vector<HookError>& errors() const noexcept;
    private:
        struct Impl;
        explicit Runtime(std::unique_ptr<Impl>) noexcept;
        std::unique_ptr<Impl> impl_;
    };
}
