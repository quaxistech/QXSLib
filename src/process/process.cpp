#include <qxs/process.hpp>
#include <algorithm>
#include <array>
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <poll.h>
#include <set>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
#include <utility>

namespace qxs::process
{
    namespace
    {
        using Clock = ops::Control::Clock;
        using namespace std::chrono;
        auto ec(std::errc e) noexcept { return std::make_error_code(e); }
        auto sys(int e = errno) noexcept { return std::error_code(e, std::generic_category()); }
        struct Fd
        {
            int value = -1;
            Fd() = default;
            ~Fd() { reset(); }
            Fd(const Fd&) = delete;
            Fd& operator=(const Fd&) = delete;
            void reset(int n = -1) noexcept { if (value >= 0) (void)::close(value); value = n; }
        };
        Result<void> make_pipe(Fd& read, Fd& write)
        {
            int f[2];
            if (::pipe2(f, O_CLOEXEC) < 0) return std::unexpected(sys());
            read.reset(f[0]); write.reset(f[1]);
            // Даже если stdin/stdout/stderr родителя закрыт, dup2 actions
            // не должны перезаписать другой исходный descriptor.
            for (auto* fd : {&read, &write})
            {
                if (fd->value < 3)
                {
                    const int n = ::fcntl(fd->value, F_DUPFD_CLOEXEC, 3);
                    if (n < 0) return std::unexpected(sys());
                    fd->reset(n);
                }
            }
            const int flags = ::fcntl(read.value, F_GETFL);
            if (flags < 0 || ::fcntl(read.value, F_SETFL, flags | O_NONBLOCK) < 0) return std::unexpected(sys());
            return {};
        }
        struct Actions
        {
            posix_spawn_file_actions_t value{};
            int init = ::posix_spawn_file_actions_init(&value);
            ~Actions() { if (init == 0) (void)::posix_spawn_file_actions_destroy(&value); }
        };
        struct Attr
        {
            posix_spawnattr_t value{};
            int init = ::posix_spawnattr_init(&value);
            ~Attr() { if (init == 0) (void)::posix_spawnattr_destroy(&value); }
        };
        // Leader не reap до завершения group cleanup: удерживаем PID от
        // повторного использования. При внешнем reaper контракт нарушен.
        struct Child
        {
            pid_t pid = -1;
            ~Child()
            {
                if (pid > 0)
                {
                    signal(SIGKILL);
                    int status = 0;
                    while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
                }
            }
            void signal(int s) const noexcept { if (::kill(-pid, s) < 0) (void)::kill(pid, s); }
        };
        bool valid(const Request& r)
        {
            if (r.executable.empty() || r.executable.front() != '/' || r.executable.size() > 4096 ||
                r.executable.find('\0') != std::string::npos || r.arguments.size() > 1024 || r.environment.size() > 1024 ||
                r.stdout_limit > 16 * 1024 * 1024 || r.stderr_limit > 16 * 1024 * 1024 ||
                r.terminate_grace < milliseconds(0) || r.terminate_grace > seconds(30) ||
                r.exit_drain_grace < milliseconds(0) || r.exit_drain_grace > seconds(30)) return false;
            std::size_t size = r.executable.size() + 1;
            std::set<std::string_view> names;
            for (const auto* list : {&r.arguments, &r.environment})
                for (const auto& str : *list)
                {
                    if (str.size() > 65536 || str.find('\0') != std::string::npos || size + str.size() + 1 > 1024 * 1024) return false;
                    size += str.size() + 1;
                    if (list == &r.environment)
                    {
                        auto n = str.find('=');
                        if (n == 0 || n == std::string::npos || !names.emplace(std::string_view(str).substr(0, n)).second) return false;
                        for (char c : std::string_view(str).substr(0, n))
                            if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_')) return false;
                    }
                }
            return true;
        }
        // Ограничиваем число read за один оборот, иначе непрерывный stdout
        // может вытеснить stderr, deadline и waitid.
        std::error_code drain(Fd& fd, std::string& data, std::size_t limit, bool& truncated) noexcept
        {
            std::array<char, 8192> bytes{};
            for (int i = 0; i < 8 && fd.value >= 0; ++i)
            {
                const auto n = ::read(fd.value, bytes.data(), bytes.size());
                if (n == 0) { fd.reset(); break; }
                if (n < 0)
                {
                    if (errno == EINTR) continue;
                    if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                    auto e = sys(); fd.reset(); return e;
                }
                const auto count = static_cast<std::size_t>(n);
                const auto take = std::min(count, limit - data.size());
                // Ёмкость зарезервирована до spawn, append не аллоцирует.
                data.append(bytes.data(), take);
                if (take != count) truncated = true;
            }
            return {};
        }
    }
    Result<Output> run(const Request& r, ops::Control control)
    {
        try
        {
            if (!valid(r)) return std::unexpected(ec(std::errc::invalid_argument));
            if (auto c = ops::check(control); !c) return std::unexpected(c.error());
            struct sigaction current{};
            if (::sigaction(SIGCHLD, nullptr, &current) < 0) return std::unexpected(sys());
            if (current.sa_handler == SIG_IGN || (current.sa_flags & SA_NOCLDWAIT) != 0)
                return std::unexpected(ec(std::errc::operation_not_permitted));
            Output result;
            result.stdout_data.reserve(r.stdout_limit); result.stderr_data.reserve(r.stderr_limit);
            std::vector<char*> argv, env;
            argv.reserve(r.arguments.size() + 2); env.reserve(r.environment.size() + 1);
            argv.push_back(const_cast<char*>(r.executable.c_str()));
            for (const auto& a : r.arguments) argv.push_back(const_cast<char*>(a.c_str()));
            argv.push_back(nullptr);
            for (const auto& e : r.environment) env.push_back(const_cast<char*>(e.c_str()));
            env.push_back(nullptr);
            Fd out, out_child, err, err_child;
            if (auto p = make_pipe(out, out_child); !p) return std::unexpected(p.error());
            if (auto p = make_pipe(err, err_child); !p) return std::unexpected(p.error());
            Actions actions; Attr attr;
            if (actions.init != 0) return std::unexpected(sys(actions.init));
            if (attr.init != 0) return std::unexpected(sys(attr.init));
            // closefrom_np (glibc >= 2.34) закрывает ВСЕ fd >= 3 в child,
            // включая неизвестные библиотеке не-CLOEXEC descriptors.
            int e = ::posix_spawn_file_actions_addopen(&actions.value, 0, "/dev/null", O_RDONLY, 0);
            if (e == 0) e = ::posix_spawn_file_actions_adddup2(&actions.value, out_child.value, 1);
            if (e == 0) e = ::posix_spawn_file_actions_adddup2(&actions.value, err_child.value, 2);
            if (e == 0) e = ::posix_spawn_file_actions_addclosefrom_np(&actions.value, 3);
            sigset_t empty{}, defaults{};
            ::sigemptyset(&empty); ::sigfillset(&defaults); ::sigdelset(&defaults, SIGKILL); ::sigdelset(&defaults, SIGSTOP);
            if (e == 0) e = ::posix_spawnattr_setsigmask(&attr.value, &empty);
            if (e == 0) e = ::posix_spawnattr_setsigdefault(&attr.value, &defaults);
            if (e == 0) e = ::posix_spawnattr_setpgroup(&attr.value, 0);
            if (e == 0) e = ::posix_spawnattr_setflags(&attr.value, POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETPGROUP);
            if (e != 0) return std::unexpected(sys(e));
            if (auto c = ops::check(control); !c) return std::unexpected(c.error());
            Child child;
            pid_t pid = -1;
            e = ::posix_spawn(&pid, r.executable.c_str(), &actions.value, &attr.value, argv.data(), env.data());
            if (e != 0) return std::unexpected(sys(e));
            child.pid = pid;
            out_child.reset(); err_child.reset();
            bool stopping = false, killed = false, exited = false;
            auto kill_at = Clock::time_point::max(), drain_at = kill_at;
            auto terminate = [&](Reason reason, std::error_code code)
            {
                if (stopping) return;
                stopping = true; result.reason = reason; result.error = code;
                child.signal(SIGTERM); kill_at = Clock::now() + r.terminate_grace;
            };
            for (;;)
            {
                auto read_out = drain(out, result.stdout_data, r.stdout_limit, result.stdout_truncated);
                auto read_err = drain(err, result.stderr_data, r.stderr_limit, result.stderr_truncated);
                if (read_out || read_err) terminate(Reason::io_error, read_out ? read_out : read_err);
                if (result.stdout_truncated || result.stderr_truncated) terminate(Reason::output_limit, ec(std::errc::no_buffer_space));
                if (!exited)
                {
                    siginfo_t info{};
                    if (::waitid(P_PID, static_cast<id_t>(pid), &info, WEXITED | WNOHANG | WNOWAIT) < 0)
                    {
                        if (errno == EINTR) continue;
                        // ECHILD: внешний reaper мог освободить PID. Больше
                        // не посылаем signal по потенциально чужому PID.
                        if (errno == ECHILD) { child.pid = -1; result.reason = Reason::io_error; result.error = sys(); return result; }
                        result.reason = Reason::io_error; result.error = sys(); return result;
                    }
                    else if (info.si_pid == pid) { exited = true; drain_at = Clock::now() + r.exit_drain_grace; }
                }
                const auto now = Clock::now();
                if (!stopping && exited && out.value < 0 && err.value < 0) break;
                if (!stopping)
                {
                    if (control.stop.stop_requested()) terminate(Reason::canceled, ec(std::errc::operation_canceled));
                    else if (now >= control.deadline) terminate(Reason::timeout, ec(std::errc::timed_out));
                    else if (exited && now >= drain_at) terminate(Reason::inherited_pipe, ec(std::errc::timed_out));
                }
                if (stopping && !killed && now >= kill_at)
                {
                    // Даже вышедший leader может оставить потомков в group.
                    child.signal(SIGKILL); killed = true;
                    drain_at = now + r.exit_drain_grace;
                }
                if (stopping && killed && exited && (now >= drain_at || (out.value < 0 && err.value < 0)))
                {
                    if (out.value >= 0) { result.stdout_truncated = true; out.reset(); }
                    if (err.value >= 0) { result.stderr_truncated = true; err.reset(); }
                    break;
                }
                std::array<pollfd, 2> fds{{{out.value, POLLIN, 0}, {err.value, POLLIN, 0}}};
                if (::poll(fds.data(), fds.size(), 10) < 0 && errno != EINTR) terminate(Reason::io_error, sys());
            }
            int status = 0;
            pid_t waited;
            do { waited = ::waitpid(pid, &status, 0); } while (waited < 0 && errno == EINTR);
            if (waited < 0)
            {
                auto code = sys(); if (errno == ECHILD) child.pid = -1;
                result.reason = Reason::io_error; result.error = code; return result;
            }
            child.pid = -1;
            if (WIFEXITED(status)) { result.exit_code = WEXITSTATUS(status); if (!stopping) result.reason = Reason::exited; }
            else if (WIFSIGNALED(status)) { result.signal = WTERMSIG(status); if (!stopping) result.reason = Reason::signaled; }
            return result;
        }
        catch (const std::bad_alloc&) { return std::unexpected(ec(std::errc::not_enough_memory)); }
    }
}
