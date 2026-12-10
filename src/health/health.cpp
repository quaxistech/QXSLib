#include <qxs/health.hpp>
#include <algorithm>
#include <mutex>

namespace qxs::health
{
    namespace
    {
        using namespace std::chrono;
        auto ec(std::errc e) noexcept { return std::make_error_code(e); }
        bool name(std::string_view s)
        {
            return !s.empty() && s.size() <= 96 && std::all_of(s.begin(), s.end(), [](char c){
                return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.';
            });
        }
        bool valid(Status s) noexcept
        {
            return s == Status::unknown || s == Status::healthy || s == Status::degraded || s == Status::unhealthy;
        }
        bool transition(Phase from, Phase to) noexcept
        {
            if (from == to) return true;
            switch (from)
            {
                case Phase::starting: return to == Phase::running || to == Phase::stopping || to == Phase::failed;
                case Phase::running: return to == Phase::stopping || to == Phase::failed;
                case Phase::stopping: return to == Phase::stopped || to == Phase::failed;
                case Phase::stopped: case Phase::failed: return false;
            }
            return false;
        }
    }
    struct Registry::Impl
    {
        struct Entry
        {
            Dependency dependency;
            Status status = Status::unknown;
            int diagnostic = 0;
            std::optional<Clock::time_point> updated;
        };
        explicit Impl(std::size_t n) : capacity(n) { entries.reserve(n); }
        const std::size_t capacity;
        mutable std::mutex mutex;
        Phase phase = Phase::starting;
        std::vector<Entry> entries;
    };
    Registry::Registry(std::unique_ptr<Impl> p) noexcept : impl_(std::move(p)) {}
    Registry::~Registry() = default;
    Result<std::unique_ptr<Registry>> Registry::create(std::size_t capacity)
    {
        if (capacity == 0 || capacity > 4096) return std::unexpected(ec(std::errc::invalid_argument));
        try { return std::unique_ptr<Registry>(new Registry(std::make_unique<Impl>(capacity))); }
        catch (const std::bad_alloc&) { return std::unexpected(ec(std::errc::not_enough_memory)); }
    }
    Result<Id> Registry::add(Dependency d)
    {
        if (!name(d.name) || (d.scope != Scope::readiness && d.scope != Scope::liveness && d.scope != Scope::both) ||
            (d.ttl && (*d.ttl < milliseconds(1) || *d.ttl > hours(24))))
            return std::unexpected(ec(std::errc::invalid_argument));
        std::lock_guard lock(impl_->mutex);
        if (impl_->phase != Phase::starting) return std::unexpected(ec(std::errc::operation_not_permitted));
        if (std::any_of(impl_->entries.begin(), impl_->entries.end(), [&](const auto& e){ return e.dependency.name == d.name; }))
            return std::unexpected(ec(std::errc::file_exists));
        if (impl_->entries.size() >= impl_->capacity) return std::unexpected(ec(std::errc::no_buffer_space));
        const auto id = impl_->entries.size();
        impl_->entries.push_back({std::move(d), Status::unknown, 0, {}});
        return id;
    }
    Result<void> Registry::report(Id id, Status s, int diagnostic)
    {
        if (!valid(s)) return std::unexpected(ec(std::errc::invalid_argument));
        std::lock_guard lock(impl_->mutex);
        if (id >= impl_->entries.size()) return std::unexpected(ec(std::errc::no_such_file_or_directory));
        if (impl_->phase == Phase::stopped || impl_->phase == Phase::failed) return std::unexpected(ec(std::errc::operation_canceled));
        auto& e = impl_->entries[id]; e.status = s; e.diagnostic = diagnostic; e.updated = Clock::now(); return {};
    }
    Result<void> Registry::set_phase(Phase p)
    {
        std::lock_guard lock(impl_->mutex);
        if (!transition(impl_->phase, p)) return std::unexpected(ec(std::errc::operation_not_permitted));
        impl_->phase = p; return {};
    }
    Result<Snapshot> Registry::snapshot() const
    {
        try
        {
            std::lock_guard lock(impl_->mutex);
            Snapshot s; s.phase = impl_->phase; s.ready = s.phase == Phase::running;
            s.live = s.phase != Phase::failed && s.phase != Phase::stopped;
            s.dependencies.reserve(impl_->entries.size());
            const auto now = Clock::now();
            for (const auto& e : impl_->entries)
            {
                Observation o; o.dependency = e.dependency; o.status = e.status; o.diagnostic = e.diagnostic;
                if (e.updated)
                {
                    const auto age = now - *e.updated;
                    o.age = duration_cast<milliseconds>(age);
                    o.stale = e.dependency.ttl && age >= *e.dependency.ttl;
                }
                const bool bad = o.stale || o.status == Status::unknown || o.status == Status::unhealthy;
                if (bad || o.status == Status::degraded) s.degraded = true;
                // Startup и drain не должны сами провоцировать restart:
                // до running и при stopping только явный failed убирает live.
                if (bad && e.dependency.required && s.phase == Phase::running)
                {
                    if (e.dependency.scope != Scope::liveness) s.ready = false;
                    if (e.dependency.scope != Scope::readiness) s.live = false;
                }
                s.dependencies.push_back(std::move(o));
            }
            if (!s.live) s.ready = false;
            return s;
        }
        catch (const std::bad_alloc&) { return std::unexpected(ec(std::errc::not_enough_memory)); }
    }
}
