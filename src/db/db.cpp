#include "internal.hpp"
#include <condition_variable>
#include <mutex>
#include <utility>

namespace qxs::db
{
    namespace
    {
        class Category final : public std::error_category
        {
        public:
            const char* name() const noexcept override { return "qxs.db"; }
            std::string message(int n) const override
            {
                switch (static_cast<Errc>(n))
                {
                    case Errc::invalid_argument: return "invalid database argument";
                    case Errc::limit: return "database resource limit";
                    case Errc::canceled: return "database operation canceled";
                    case Errc::timeout: return "database deadline exceeded";
                    case Errc::connect: return "database connection failed";
                    case Errc::connection_lost: return "database connection lost";
                    case Errc::sql: return "database statement failed";
                    case Errc::constraint: return "database constraint violation";
                    case Errc::busy: return "database lock busy";
                    case Errc::serialization: return "database serialization failure";
                    case Errc::transaction_state: return "invalid transaction state";
                    case Errc::pool_closed: return "database pool closed";
                    case Errc::pool_full: return "database pool wait limit";
                    case Errc::migration_mismatch: return "database migration history mismatch";
                    case Errc::journal_conflict: return "operation journal conflict";
                    case Errc::internal: return "internal database failure";
                }
                return "unknown database error";
            }
        };
    }
    std::error_code make_error_code(Errc e) noexcept
    { static const Category category; return {static_cast<int>(e), category}; }
    Outcome<void> check(Control c) noexcept
    {
        if (c.stop.stop_requested()) return std::unexpected(detail::fail(Errc::canceled));
        if (Control::Clock::now() >= c.deadline) return std::unexpected(detail::fail(Errc::timeout));
        return {};
    }
}

namespace qxs::db::detail
{
    struct PoolState
    {
        PoolOptions options;
        Pool::Factory factory;
        std::mutex mutex;
        std::condition_variable_any changed;
        std::vector<std::unique_ptr<Driver>> idle;
        std::size_t total = 0, leased = 0, waiting = 0;
        bool closed = false;
        PoolState(PoolOptions o, Pool::Factory f) : options(o), factory(std::move(f))
        { idle.reserve(o.connections); }

        // Под mutex только bookkeeping. Закрытие native handle — снаружи.
        void release(std::unique_ptr<Driver> d) noexcept
        {
            bool recycled = false;
            {
                std::lock_guard lock(mutex);
                if (!closed && d && d->status() == Tx::idle)
                {
                    idle.push_back(std::move(d)); // capacity резервирована при create.
                    --leased;
                    recycled = true;
                }
            }
            if (!recycled)
            {
                // Слот не освобождается, пока native handle ещё существует.
                d.reset();
                std::lock_guard lock(mutex);
                --leased;
                --total;
            }
            changed.notify_all();
        }
    };
    struct State
    {
        std::unique_ptr<Driver> driver;
        std::shared_ptr<PoolState> pool;
        bool transaction = false;
        bool failed = false;
        bool read_only = false;
        explicit State(std::unique_ptr<Driver> d) : driver(std::move(d)) {}
        ~State()
        {
            if (pool) pool->release(std::move(driver));
        }
    };

    Outcome<Rows> run(State& s, std::string_view sql, const Parameters& p, Control c, bool internal)
    {
        try
        {
            if (s.driver->status() == Tx::unknown)
                return std::unexpected(fail(Errc::connection_lost));
            if (auto v = validate(s.driver->limits_, sql, p, c); !v)
                return std::unexpected(v.error());
            auto result = s.driver->run(sql, p, c, internal, !internal && s.transaction && s.read_only);
            if (!result && result.error().code == make_error_code(Errc::connection_lost)) s.driver->poison();
            return result;
        }
        catch (...)
        {
            // Исключение после отправки SQL не позволяет определить исход.
            // Не возвращаем такой handle в пул.
            s.driver->poison();
            return std::unexpected(fail(Errc::internal, true));
        }
    }
}

namespace qxs::db
{
    using detail::fail;
    using detail::Tx;
    Session detail_session(std::unique_ptr<detail::Driver> d)
    { return Session(std::make_shared<detail::State>(std::move(d))); }
    Session::Session(std::shared_ptr<detail::State> s) noexcept : state_(std::move(s)) {}
    Session::Session(Session&&) noexcept = default;
    Session& Session::operator=(Session&&) noexcept = default;
    Session::~Session() = default;
    bool Session::valid() const noexcept { return state_ && state_->driver->status() != Tx::unknown; }
    Backend Session::backend() const noexcept { return state_->driver->backend(); } // Требует неперемещённый объект.
    bool Session::file_backed_sqlite() const noexcept { return valid() && state_->driver->file_backed_sqlite(); }
    Outcome<Rows> Session::execute(std::string_view sql, const Parameters& p, Control c)
    {
        if (!state_ || state_->transaction || state_->driver->status() != Tx::idle)
            return std::unexpected(fail(Errc::transaction_state));
        auto r = detail::run(*state_, sql, p, c, false);
        // SQL управления транзакциями вне API нарушает контракт владения.
        // Даже при ошибке не возвращаем открытый transaction в pool.
        if (state_->driver->status() != Tx::idle && state_->driver->status() != Tx::unknown)
        {
            state_->driver->poison();
            return std::unexpected(fail(Errc::transaction_state, true));
        }
        return r;
    }
    Outcome<Transaction> Session::begin(Control c, TransactionOptions o)
    {
        if (!state_ || state_->transaction || state_->driver->status() != Tx::idle)
            return std::unexpected(fail(Errc::transaction_state));
        std::string_view sql;
        if (backend()==Backend::postgres)
        {
            if (o.sqlite_immediate) return std::unexpected(fail(Errc::invalid_argument));
            switch (o.isolation)
            {
                case Isolation::default_level: case Isolation::read_committed:
                    sql=o.read_only?"BEGIN ISOLATION LEVEL READ COMMITTED READ ONLY":"BEGIN ISOLATION LEVEL READ COMMITTED READ WRITE"; break;
                case Isolation::repeatable_read:
                    sql=o.read_only?"BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY":"BEGIN ISOLATION LEVEL REPEATABLE READ READ WRITE"; break;
                case Isolation::serializable:
                    sql=o.read_only?"BEGIN ISOLATION LEVEL SERIALIZABLE READ ONLY":"BEGIN ISOLATION LEVEL SERIALIZABLE READ WRITE"; break;
                default: return std::unexpected(fail(Errc::invalid_argument));
            }
        }
        else
        {
            if (o.isolation!=Isolation::default_level || (o.read_only&&o.sqlite_immediate))
                return std::unexpected(fail(Errc::invalid_argument));
            sql=o.sqlite_immediate?"BEGIN IMMEDIATE":"BEGIN";
        }
        auto r = detail::run(*state_, sql, {}, c, true);
        if (!r || state_->driver->status() != Tx::active)
        {
            if (state_->driver->status() != Tx::idle) state_->driver->poison();
            return std::unexpected(r ? fail(Errc::transaction_state, true) : r.error());
        }
        state_->transaction = true;
        state_->failed = false;
        state_->read_only = o.read_only;
        return Transaction(state_);
    }
    Transaction::Transaction(std::shared_ptr<detail::State> s) noexcept : state_(std::move(s)) {}
    Transaction::Transaction(Transaction&&) noexcept = default;
    Transaction& Transaction::operator=(Transaction&& other) noexcept
    {
        if (this != &other) { cleanup(); state_ = std::move(other.state_); }
        return *this;
    }
    Transaction::~Transaction() { cleanup(); }
    Outcome<Rows> Transaction::execute(std::string_view sql, const Parameters& p, Control c)
    {
        if (!state_ || state_->failed || state_->driver->status() != Tx::active)
            return std::unexpected(fail(Errc::transaction_state));
        auto r = detail::run(*state_, sql, p, c, false);
        if (!r) state_->failed = true;
        // SQLite может автоматически rollback при FULL, IOERR, INTERRUPT.
        // Не позволяем в этом случае случайно продолжить в autocommit.
        if (state_->driver->status() != Tx::active)
        {
            state_->failed = true;
            if (r)
            {
                state_->driver->poison();
                return std::unexpected(fail(Errc::transaction_state, true));
            }
        }
        return r;
    }
    Outcome<void> Transaction::commit(Control c)
    {
        if (!state_ || state_->failed || state_->driver->status() != Tx::active)
            return std::unexpected(fail(Errc::transaction_state));
        auto r = detail::run(*state_, "COMMIT", {}, c, true);
        const bool ok = r && state_->driver->status() == Tx::idle &&
            (state_->driver->backend() == Backend::sqlite || r->command == "COMMIT");
        if (!ok) state_->driver->poison(); // Не переиспользуем неопределённое состояние.
        state_->transaction = false;
        state_.reset();
        if (!ok) return std::unexpected(r ? fail(Errc::transaction_state, true) : r.error());
        return {};
    }
    Outcome<void> Transaction::rollback(Control c)
    {
        if (!state_) return std::unexpected(fail(Errc::transaction_state));
        Outcome<Rows> r = Rows{};
        if (state_->driver->status() != Tx::idle)
            r = detail::run(*state_, "ROLLBACK", {}, c, true);
        if (!r || state_->driver->status() != Tx::idle) state_->driver->poison();
        const bool ok = r && state_->driver->status() == Tx::idle;
        state_->transaction = false;
        state_.reset();
        if (!ok) return std::unexpected(r ? fail(Errc::transaction_state) : r.error());
        return {};
    }
    void Transaction::cleanup() noexcept
    {
        if (!state_) return;
        try { static_cast<void>(rollback({Control::Clock::now()+std::chrono::seconds(2), {}})); }
        catch (...)
        {
            if (state_) { state_->driver->poison(); state_->transaction = false; state_.reset(); }
        }
    }

    Pool::Pool(std::shared_ptr<detail::PoolState> s) noexcept : state_(std::move(s)) {}
    Pool::~Pool() { close(); }
    Outcome<std::unique_ptr<Pool>> Pool::create(PoolOptions o, Factory f)
    {
        if (!f || !o.connections || o.connections > 1024 || o.waiters > 65536)
            return std::unexpected(fail(Errc::invalid_argument));
        try { return std::unique_ptr<Pool>(new Pool(std::make_shared<detail::PoolState>(o, std::move(f)))); }
        catch (...) { return std::unexpected(fail(Errc::internal)); }
    }
    Outcome<Session> Pool::acquire(Control c)
    {
        auto s = state_;
        std::unique_ptr<detail::Driver> driver;
        {
            std::unique_lock lock(s->mutex);
            auto ready = [&] { return s->closed || !s->idle.empty() || s->total < s->options.connections; };
            if (auto v = check(c); !v) return std::unexpected(v.error());
            if (!ready())
            {
                if (s->waiting >= s->options.waiters) return std::unexpected(fail(Errc::pool_full));
                ++s->waiting;
                try { s->changed.wait_until(lock, c.stop, c.deadline, ready); }
                catch (...) { --s->waiting; return std::unexpected(fail(Errc::internal)); }
                --s->waiting;
            }
            if (auto v = check(c); !v) return std::unexpected(v.error());
            if (s->closed) return std::unexpected(fail(Errc::pool_closed));
            if (!s->idle.empty()) { driver = std::move(s->idle.back()); s->idle.pop_back(); }
            else ++s->total;
            ++s->leased; // Включает connect/reset до публикации Session.
        }
        bool handed_off = false;
        try
        {
            std::shared_ptr<detail::State> lease;
            if (driver)
            {
                auto r = driver->reset(c);
                if (!r) { driver->poison(); s->release(std::move(driver)); return std::unexpected(r.error()); }
                lease = std::make_shared<detail::State>(std::move(driver));
            }
            else
            {
                auto r = s->factory(c);
                if (!r) { s->release({}); return std::unexpected(r.error()); }
                lease = std::move(r->state_);
                if (!lease || lease.use_count() != 1 || lease->pool || lease->transaction || lease->driver->status() != Tx::idle)
                { lease.reset(); s->release({}); return std::unexpected(fail(Errc::transaction_state)); }
            }
            lease->pool = s; // С этого момента destructor отвечает за accounting.
            handed_off = true;
            if (auto v = check(c); !v) return std::unexpected(v.error());
            {
                std::lock_guard lock(s->mutex);
                if (s->closed) return std::unexpected(fail(Errc::pool_closed));
            }
            return Session(std::move(lease));
        }
        catch (...) { if (!handed_off) { driver.reset(); s->release({}); } return std::unexpected(fail(Errc::internal)); }
    }
    void Pool::close() noexcept
    {
        auto s = state_;
        std::vector<std::unique_ptr<detail::Driver>> old;
        {
            std::lock_guard lock(s->mutex);
            s->closed = true;
            old.swap(s->idle);
        }
        const auto count = old.size();
        old.clear();
        { std::lock_guard lock(s->mutex); s->total -= count; }
        s->changed.notify_all();
    }
    Outcome<void> Pool::wait_closed(Control c)
    {
        auto s = state_;
        std::unique_lock lock(s->mutex);
        if (!s->closed) return std::unexpected(fail(Errc::transaction_state));
        try
        {
            if (s->changed.wait_until(lock, c.stop, c.deadline, [&] { return s->total == 0; })) return {};
            return check(c);
        }
        catch (...) { return std::unexpected(fail(Errc::internal)); }
    }
    PoolStatistics Pool::statistics() const
    {
        std::lock_guard lock(state_->mutex);
        return {state_->total, state_->idle.size(), state_->leased, state_->waiting, state_->closed};
    }
}
