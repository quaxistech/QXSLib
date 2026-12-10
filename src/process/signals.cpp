#include <qxs/process.hpp>
#include <atomic>
#include <cerrno>
#include <csignal>
#include <poll.h>
#include <pthread.h>
#include <sys/signalfd.h>
#include <unistd.h>

namespace qxs::process
{
    namespace
    {
        std::atomic_flag active = ATOMIC_FLAG_INIT;
        auto ec(std::errc e) noexcept { return std::make_error_code(e); }
        auto sys(int e = errno) noexcept { return std::error_code(e, std::generic_category()); }
        int native(Signal s) noexcept
        {
            switch (s)
            {
                case Signal::interrupt: return SIGINT;
                case Signal::terminate: return SIGTERM;
                case Signal::reload: return SIGHUP;
                case Signal::user1: return SIGUSR1;
                case Signal::user2: return SIGUSR2;
            }
            return -1;
        }
    }
    struct Signals::Impl
    {
        sigset_t previous{};
        pthread_t owner = ::pthread_self();
        int fd = -1;
        bool owns = false;
    };
    Signals::Signals(std::unique_ptr<Impl> p) noexcept : impl_(std::move(p)) {}
    Result<std::unique_ptr<Signals>> Signals::create(std::span<const Signal> signals)
    {
        if (signals.empty() || signals.size() > 5) return std::unexpected(ec(std::errc::invalid_argument));
        sigset_t mask{}; ::sigemptyset(&mask);
        for (auto s : signals)
        {
            const int n = native(s);
            if (n < 0 || ::sigismember(&mask, n) == 1) return std::unexpected(ec(std::errc::invalid_argument));
            // SIG_IGN может отбрасывать сигналы даже при блокировке.
            struct sigaction action{};
            if (::sigaction(n, nullptr, &action) < 0) return std::unexpected(sys());
            if (action.sa_handler != SIG_DFL) return std::unexpected(ec(std::errc::operation_not_permitted));
            ::sigaddset(&mask, n);
        }
        try
        {
            auto p = std::unique_ptr<Signals>(new Signals(std::make_unique<Impl>()));
            if (active.test_and_set()) return std::unexpected(ec(std::errc::device_or_resource_busy));
            const int e = ::pthread_sigmask(SIG_BLOCK, &mask, &p->impl_->previous);
            if (e != 0) { active.clear(); return std::unexpected(sys(e)); }
            p->impl_->owns = true;
            p->impl_->fd = ::signalfd(-1, &mask, SFD_NONBLOCK | SFD_CLOEXEC);
            if (p->impl_->fd < 0) return std::unexpected(sys());
            return p;
        }
        catch (const std::bad_alloc&) { return std::unexpected(ec(std::errc::not_enough_memory)); }
    }
    Signals::~Signals()
    {
        // Ошибка владения thread-local mask — нарушение контракта, а не
        // возможность безопасно восстановить её на произвольном потоке.
        if (!close()) std::terminate();
    }
    Result<void> Signals::close() noexcept
    {
        if (!impl_->owns) return {};
        if (!::pthread_equal(impl_->owner, ::pthread_self())) return std::unexpected(ec(std::errc::operation_not_permitted));
        if (impl_->fd >= 0) { (void)::close(impl_->fd); impl_->fd = -1; }
        const int e = ::pthread_sigmask(SIG_SETMASK, &impl_->previous, nullptr);
        if (e != 0) return std::unexpected(sys(e));
        impl_->owns = false; active.clear(); return {};
    }
    Result<Signal> Signals::wait(ops::Control control)
    {
        if (!impl_->owns || impl_->fd < 0 || !::pthread_equal(impl_->owner, ::pthread_self()))
            return std::unexpected(ec(std::errc::operation_not_permitted));
        for (;;)
        {
            if (auto c = ops::check(control); !c) return std::unexpected(c.error());
            signalfd_siginfo info{};
            const auto count = ::read(impl_->fd, &info, sizeof(info));
            if (count == static_cast<ssize_t>(sizeof(info)))
            {
                for (auto s : {Signal::interrupt, Signal::terminate, Signal::reload, Signal::user1, Signal::user2})
                    if (info.ssi_signo == static_cast<unsigned>(native(s))) return s;
                return std::unexpected(ec(std::errc::protocol_error));
            }
            if (count >= 0) return std::unexpected(ec(std::errc::io_error));
            if (errno == EINTR) continue;
            if (errno != EAGAIN && errno != EWOULDBLOCK) return std::unexpected(sys());
            pollfd f{impl_->fd, POLLIN, 0};
            if (::poll(&f, 1, 10) < 0 && errno != EINTR) return std::unexpected(sys());
        }
    }
}
