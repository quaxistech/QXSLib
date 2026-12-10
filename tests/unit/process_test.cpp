#include <qxs/process.hpp>
#include "ops_test_support.hpp"
#include <array>
#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <fcntl.h>
#include <pthread.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <unistd.h>

using namespace std::chrono_literals;
using namespace qxs::process;
using Clock = qxs::ops::Control::Clock;
using test::check;
using test::take;

namespace
{
    // Сам executable служит child fixture; shell не используется даже в тесте.
    int child(int argc, char** argv)
    {
        if (argc < 3) return 91;
        const std::string_view mode = argv[2];
        if (mode == "io")
        {
            char data{};
            if (::read(STDIN_FILENO, &data, 1) != 0 || argc != 5 || std::string_view(argv[3]) != "literal; $(test)" ||
                std::getenv("QXS_TEST") == nullptr || std::string_view(std::getenv("QXS_TEST")) != "value" || std::getenv("HOME")) return 92;
            if (::fcntl(std::atoi(argv[4]), F_GETFD) != -1 || errno != EBADF) return 93;
            std::array<char, 4096> buf{}; buf.fill('a');
            for (int i = 0; i < 32; ++i)
            {
                if (::write(STDOUT_FILENO, buf.data(), buf.size()) != static_cast<ssize_t>(buf.size())) return 94;
                if (::write(STDERR_FILENO, "err\0", 4) != 4) return 95;
            }
            return 7;
        }
        if (mode == "signal") { ::raise(SIGUSR2); return 96; }
        if (mode == "wait")
        {
            (void)::signal(SIGTERM, SIG_IGN);
            // Маркер подтверждает готовность child к проверке SIGTERM/SIGKILL.
            // Не игнорируем результат write: ошибка или неполная запись
            // означают, что fixture не готов. EINTR допускает повтор.
            ssize_t written;
            do
            {
                written = ::write(STDOUT_FILENO, "ready", 5);
            }
            while (written < 0 && errno == EINTR);
            if (written != 5) return 99;
            for (;;) ::pause();
        }
        if (mode == "inherited")
        {
            const auto p = ::fork();
            if (p < 0) return 97;
            if (p == 0) { for (;;) ::pause(); }
            return 0; // descendant удерживает stdout/stderr.
        }
        return 98;
    }
    Request request(std::string mode)
    {
        Request r;
        r.executable = "/proc/self/exe";
        // /proc/self/exe при exec из posix_spawn относится к самому child
        // до exec, то есть к данному fixture executable.
        r.arguments = {"--child", std::move(mode)};
        r.terminate_grace = 30ms; r.exit_drain_grace = 30ms;
        return r;
    }
    void process_tests()
    {
        auto r = request("io");
        int fd = ::open("/dev/null", O_RDONLY);
        check(fd >= 3, "fixture descriptor");
        r.arguments.push_back("literal; $(test)"); r.arguments.push_back(std::to_string(fd));
        r.environment = {"QXS_TEST=value"};
        auto result = run(r, {Clock::now() + 5s, {}}); (void)::close(fd);
        auto out = take(std::move(result), "capture");
        check(out.reason == Reason::exited && out.exit_code == 7 && !out.success(), "exit code");
        check(out.stdout_data == std::string(32 * 4096, 'a') && out.stderr_data.size() == 128 && out.stderr_data[3] == '\0', "binary capture both pipes");
        auto sig = take(run(request("signal"), {Clock::now() + 3s, {}}), "signal child");
        check(sig.reason == Reason::signaled && sig.signal == SIGUSR2, "signal termination");
        auto timeout = take(run(request("wait"), {Clock::now() + 400ms, {}}), "deadline");
        check(timeout.reason == Reason::timeout && timeout.signal == SIGKILL && timeout.stdout_data == "ready", "TERM then KILL");
        std::stop_source stop;
        std::jthread canceller([&]{std::this_thread::sleep_for(100ms); (void)stop.request_stop();});
        auto canceled = take(run(request("wait"), {Clock::now() + 3s, stop.get_token()}), "cancel");
        check(canceled.reason == Reason::canceled, "cancel reason");
        r = request("wait"); r.stdout_limit = 2;
        auto limit = take(run(r, {Clock::now() + 3s, {}}), "output limit");
        check(limit.reason == Reason::output_limit && limit.stdout_truncated && limit.stdout_data == "re", "bounded capture");
        // Только тестовый процесс становится subreaper, чтобы собрать
        // orphan после проверки group kill, не оставляя zombies в CI.
        check(::prctl(PR_SET_CHILD_SUBREAPER, 1) == 0, "subreaper");
        auto inherited = take(run(request("inherited"), {Clock::now() + 3s, {}}), "inherited pipe");
        check(inherited.reason == Reason::inherited_pipe, "descendant pipe timeout");
        int status = 0;
        test::until([&]{auto p = ::waitpid(-1, &status, WNOHANG); return p > 0 || (p < 0 && errno == ECHILD);}, "reap grandchild");
        check(::waitpid(-1, &status, WNOHANG) < 0 && errno == ECHILD, "no child leak");
        r.executable = "/does-not-exist/qxs"; check(!run(r), "spawn error");
        r.executable = "relative"; check(!run(r), "absolute path required");
        r = request("io"); r.environment = {"X=1", "X=2"}; check(!run(r), "duplicate env");
        check(!run(request("wait"), {Clock::now() - 1ms, {}}), "pre-spawn deadline");
    }
    void signal_tests()
    {
        // До создания waiter threads. SIGUSR1 имеет default disposition.
        sigset_t before{}, after{};
        check(::pthread_sigmask(SIG_SETMASK, nullptr, &before) == 0, "original mask");
        const std::array names{Signal::user1, Signal::terminate};
        auto s = take(Signals::create(names), "signals");
        check(!Signals::create(names), "single owner");
        std::jthread sender([]{ (void)::kill(::getpid(), SIGUSR1); }); sender.join();
        check(take(s->wait({Clock::now() + 1s, {}}), "signal wait") == Signal::user1, "signal delivered");
        auto timeout = s->wait({Clock::now() + 20ms, {}});
        check(!timeout && timeout.error() == std::errc::timed_out, "signal timeout");
        test::ok(s->close(), "restore signal mask");
        check(::pthread_sigmask(SIG_SETMASK, nullptr, &after) == 0, "read restored mask");
        for (int n : {SIGUSR1, SIGTERM, SIGINT}) check(::sigismember(&before, n) == ::sigismember(&after, n), "mask restored");
    }
}
int main(int argc, char** argv)
{
    if (argc > 1 && std::string_view(argv[1]) == "--child") return child(argc, argv);
    return test::run([]{process_tests(); signal_tests();});
}
