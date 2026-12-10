#pragma once

#include <qxs/operation.hpp>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace qxs::health
{
    using Clock = ops::Control::Clock;
    enum class Phase { starting, running, stopping, stopped, failed };
    enum class Status { unknown, healthy, degraded, unhealthy };
    enum class Scope { readiness, liveness, both };
    using Id = std::size_t;
    struct Dependency
    {
        std::string name;
        Scope scope = Scope::readiness;
        bool required = true;
        std::optional<std::chrono::milliseconds> ttl{std::chrono::seconds(30)};
    };
    struct Observation
    {
        Dependency dependency;
        Status status = Status::unknown;
        int diagnostic = 0; // Прикладной безопасный код, не exception.what/SQL/URL.
        bool stale = false;
        std::optional<std::chrono::milliseconds> age;
    };
    struct Snapshot
    {
        Phase phase = Phase::starting;
        bool live = true, ready = false, degraded = false;
        std::vector<Observation> dependencies;
    };
    // Registry не запускает probes и не блокирует сетевой handler на DB.
    // Приложение выполняет probes через Scheduler/Pool и публикует результат.
    // Id локален данному экземпляру, имена неизменяемы и уникальны.
    class Registry final
    {
    public:
        [[nodiscard]] static Result<std::unique_ptr<Registry>> create(std::size_t capacity = 128);
        ~Registry();
        Registry(const Registry&) = delete;
        Registry& operator=(const Registry&) = delete;
        [[nodiscard]] Result<Id> add(Dependency);
        [[nodiscard]] Result<void> report(Id, Status, int diagnostic = 0);
        [[nodiscard]] Result<void> set_phase(Phase);
        [[nodiscard]] Result<Snapshot> snapshot() const;
    private:
        struct Impl;
        explicit Registry(std::unique_ptr<Impl>) noexcept;
        std::unique_ptr<Impl> impl_;
    };
}
