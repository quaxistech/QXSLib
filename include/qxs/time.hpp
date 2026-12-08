#pragma once

#include <qxs/result.hpp>

#include <chrono>
#include <string>
#include <string_view>

namespace qxs
{
    // Системное Unix-время с явно заданной точностью до микросекунды.
    // Для измерения интервалов используем непосредственно steady_clock.
    using UtcTime = std::chrono::sys_time<std::chrono::microseconds>;

    // Строгий профиль RFC 3339: известное смещение, 0..6 цифр дроби,
    // годы 0001..9999 после перевода в UTC, без високосных секунд.
    [[nodiscard]] Result<UtcTime> parse_utc_timestamp(std::string_view text) noexcept;

    // Канонический UTC: YYYY-MM-DDTHH:MM:SS.ffffffZ.
    [[nodiscard]] Result<std::string> format_utc_timestamp(UtcTime time);

    // Сложение с проверкой переполнения представления time_point.
    [[nodiscard]] Result<UtcTime> checked_shift(
        UtcTime time, std::chrono::microseconds delta) noexcept;
}
