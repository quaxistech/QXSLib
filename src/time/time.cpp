#include <qxs/time.hpp>

#include <array>
#include <cstdio>
#include <limits>

namespace qxs
{
    namespace
    {
        using namespace std::chrono;

        constexpr auto min_date = sys_days{year{1}/January/1};
        constexpr auto max_date = sys_days{year{9999}/December/31} + days{1};

        // Читаем ровно count ASCII-цифр. Не принимаем пробелы, знаки,
        // частично разобранные значения и локализованные цифры.
        int digits(std::string_view text, std::size_t pos, std::size_t count) noexcept
        {
            if (pos > text.size() || count > text.size() - pos)
            {
                return -1;
            }
            int value = 0;
            for (std::size_t i = 0; i < count; ++i)
            {
                const char c = text[pos + i];
                if (c < '0' || c > '9')
                {
                    return -1;
                }
                value = value * 10 + (c - '0');
            }
            return value;
        }
    }

    Result<UtcTime> parse_utc_timestamp(std::string_view text) noexcept
    {
        using namespace std::chrono;
        const auto invalid = std::unexpected(make_error_code(Errc::invalid_timestamp));

        if (text.size() < 20 || text.size() > 32 || text[4] != '-' ||
            text[7] != '-' || (text[10] != 'T' && text[10] != 't') ||
            text[13] != ':' || text[16] != ':')
        {
            return invalid;
        }

        const int y = digits(text, 0, 4);
        const int m = digits(text, 5, 2);
        const int d = digits(text, 8, 2);
        const int h = digits(text, 11, 2);
        const int min = digits(text, 14, 2);
        const int sec = digits(text, 17, 2);
        if (y < 1 || m < 1 || m > 12 || d < 1 || d > 31 ||
            h < 0 || h > 23 || min < 0 || min > 59 || sec < 0 || sec > 59)
        {
            return invalid;
        }

        // Стандартный календарь проверяет длину месяца и високосный год.
        const year_month_day date{year{y}, month{static_cast<unsigned>(m)},
                                  day{static_cast<unsigned>(d)}};
        if (!date.ok())
        {
            return invalid;
        }

        std::size_t pos = 19;
        int fraction = 0;
        if (text[pos] == '.')
        {
            const auto first = ++pos;
            while (pos < text.size() && text[pos] >= '0' && text[pos] <= '9')
            {
                if (pos - first == 6)
                {
                    return invalid;
                }
                fraction = fraction * 10 + (text[pos++] - '0');
            }
            if (pos == first)
            {
                return invalid;
            }
            for (auto n = pos - first; n < 6; ++n)
            {
                fraction *= 10;
            }
        }
        if (pos == text.size())
        {
            return invalid;
        }

        int offset = 0;
        if (text[pos] == 'Z' || text[pos] == 'z')
        {
            if (text.size() - pos != 1)
            {
                return invalid;
            }
        }
        else if (text[pos] == '+' || text[pos] == '-')
        {
            if (text.size() - pos != 6 || text[pos + 3] != ':')
            {
                return invalid;
            }
            const int oh = digits(text, pos + 1, 2);
            const int om = digits(text, pos + 4, 2);
            if (oh < 0 || oh > 23 || om < 0 || om > 59 ||
                (text[pos] == '-' && oh == 0 && om == 0))
            {
                return invalid;
            }
            offset = (oh * 60 + om) * (text[pos] == '-' ? -1 : 1);
        }
        else
        {
            return invalid;
        }

        // UTC = локальное время минус указанное смещение.
        const UtcTime result = sys_days{date} + hours{h} + minutes{min - offset} +
                               seconds{sec} + microseconds{fraction};
        if (result < min_date || result >= max_date)
        {
            return invalid;
        }
        return result;
    }

    Result<std::string> format_utc_timestamp(UtcTime time)
    {
        using namespace std::chrono;
        if (time < min_date || time >= max_date)
        {
            return std::unexpected(make_error_code(Errc::invalid_timestamp));
        }
        // floor, в отличие от усечения к нулю, корректен до Unix epoch.
        const auto day_start = floor<days>(time);
        const year_month_day date{day_start};
        const hh_mm_ss clock{time - day_start};
        std::array<char, 28> buffer{};
        const int count = std::snprintf(buffer.data(), buffer.size(),
            "%04d-%02u-%02uT%02d:%02d:%02d.%06dZ",
            static_cast<int>(date.year()), static_cast<unsigned>(date.month()),
            static_cast<unsigned>(date.day()), static_cast<int>(clock.hours().count()),
            static_cast<int>(clock.minutes().count()), static_cast<int>(clock.seconds().count()),
            static_cast<int>(clock.subseconds().count()));
        if (count != 27)
        {
            return std::unexpected(std::make_error_code(std::errc::io_error));
        }
        return std::string{buffer.data(), 27};
    }

    Result<UtcTime> checked_shift(UtcTime time, std::chrono::microseconds delta) noexcept
    {
        using Rep = std::chrono::microseconds::rep;
        const auto t = time.time_since_epoch().count();
        const auto d = delta.count();
        // Проверяем ДО сложения: переполнение знакового целого — UB.
        if ((d > 0 && t > std::numeric_limits<Rep>::max() - d) ||
            (d < 0 && t < std::numeric_limits<Rep>::min() - d))
        {
            return std::unexpected(std::make_error_code(std::errc::value_too_large));
        }
        return UtcTime{std::chrono::microseconds{t + d}};
    }
}
