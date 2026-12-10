#pragma once

#include <qxs/result.hpp>
#include <chrono>
#include <stop_token>

namespace qxs::ops
{
    // Монотонный абсолютный deadline: изменение UTC не продлевает операцию.
    // Токен кооперативный. Он не прерывает произвольный системный вызов.
    struct Control
    {
        using Clock = std::chrono::steady_clock;
        Clock::time_point deadline = Clock::time_point::max();
        std::stop_token stop{};
    };

    [[nodiscard]] inline Result<void> check(Control control) noexcept
    {
        if (control.stop.stop_requested())
            return std::unexpected(std::make_error_code(std::errc::operation_canceled));
        if (Control::Clock::now() >= control.deadline)
            return std::unexpected(std::make_error_code(std::errc::timed_out));
        return {};
    }
}
