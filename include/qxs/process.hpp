#pragma once

#include <qxs/operation.hpp>
#include <chrono>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace qxs::process
{
    // Только доверенный executable, arguments и environment. Не shell,
    // PATH lookup или подстановка команд. stdin = /dev/null. Окружение
    // явно задаётся вызывающим кодом; по умолчанию пустое.
    struct Request
    {
        std::string executable;
        std::vector<std::string> arguments;
        std::vector<std::string> environment; // NAME=value, без дубликатов.
        std::size_t stdout_limit = 1024 * 1024;
        std::size_t stderr_limit = 1024 * 1024;
        std::chrono::milliseconds terminate_grace{500};
        std::chrono::milliseconds exit_drain_grace{200};
    };
    enum class Reason { exited, signaled, canceled, timeout, output_limit, io_error, inherited_pipe };
    struct Output
    {
        Reason reason = Reason::io_error;
        std::optional<int> exit_code;
        std::optional<int> signal;
        std::error_code error{};
        std::string stdout_data;
        std::string stderr_data;
        bool stdout_truncated = false, stderr_truncated = false;
        // В отличие от reason, код завершения относится непосредственно
        // к leader процесса (может выйти 0 после получения SIGTERM).
        [[nodiscard]] bool success() const noexcept { return reason == Reason::exited && exit_code == 0; }
    };
    // Выполнять на worker, не в Asio strand. После spawn результат всегда
    // описывает наблюдённое завершение, включая отмену/сигнал. Внешний
    // SIGCHLD reaper запрещён. Process group не sandbox: setsid может
    // вывести потомка из группы. Дедлайн не ограничивает kernel wait/reap.
    [[nodiscard]] Result<Output> run(const Request&, ops::Control = {
        ops::Control::Clock::now() + std::chrono::seconds(30), {}});

    enum class Signal { interrupt, terminate, reload, user1, user2 };
    // Устанавливается управляющим потоком ДО создания остальных threads.
    // Все потомки наследуют маску. Один экземпляр на процесс, один waiter.
    // close/destructor на создавшем потоке ПОСЛЕ join других threads.
    // Не устанавливает process-wide handlers; стандартные сигналы могут
    // коалесцироваться. Восстановление mask может доставить pending signal.
    class Signals final
    {
    public:
        [[nodiscard]] static Result<std::unique_ptr<Signals>> create(std::span<const Signal>);
        ~Signals();
        Signals(const Signals&) = delete;
        Signals& operator=(const Signals&) = delete;
        [[nodiscard]] Result<Signal> wait(ops::Control = {});
        [[nodiscard]] Result<void> close() noexcept;
    private:
        struct Impl;
        explicit Signals(std::unique_ptr<Impl>) noexcept;
        std::unique_ptr<Impl> impl_;
    };
}
