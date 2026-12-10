#pragma once

#include <qxs/result.hpp>
#include <array>
#include <compare>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace qxs::decimal
{
    // Категория ошибок Decimal; Money передаёт эти ошибки без изменений.
    // std::errc используется там, где уже существует точная общая ошибка.
    enum class Errc { invalid_format = 1, overflow, inexact, division_by_zero };
    [[nodiscard]] std::error_code make_error_code(Errc) noexcept;

    enum class Rounding
    {
        exact,             // Запрет потери ненулевых цифр.
        toward_zero,       // Усечение независимо от знака.
        away_from_zero,    // Увеличение модуля при любом остатке.
        floor,             // К минус бесконечности.
        ceil,              // К плюс бесконечности.
        half_away,         // Ближайшее; половина — от нуля.
        half_even          // Ближайшее; половина — к чётному.
    };

    namespace detail { struct Access; }

    // Значение = sign * coefficient / 10^scale. 38 десятичных цифр
    // коэффициента и scale 0..38. Это не SQL NUMERIC произвольной длины.
    // Например, максимальное положительное целое — 10^38-1, а минимальное
    // положительное значение — 10^-38. Ноль всегда имеет scale=0.
    // Конечные нули дробной части удаляются (каноническое представление).
    // Два uint64_t хранят модуль коэффициента, а не его ASCII-строку.
    // Boost.Multiprecision остаётся PRIVATE-деталью реализации.
    // Не существует неявного преобразования из double или строки.
    class Decimal final
    {
    public:
        static constexpr unsigned max_digits = 38;
        static constexpr unsigned max_scale = 38;
        static constexpr std::size_t max_input_bytes = 128;
        constexpr Decimal() noexcept = default;
        [[nodiscard]] static Result<Decimal> parse(std::string_view);
        [[nodiscard]] static Result<Decimal> from_scaled(std::int64_t coefficient, unsigned scale = 0);
        [[nodiscard]] bool is_zero() const noexcept { return magnitude_[0] == 0 && magnitude_[1] == 0; }
        [[nodiscard]] bool negative() const noexcept { return negative_; }
        [[nodiscard]] unsigned scale() const noexcept { return scale_; }
        [[nodiscard]] Decimal negated() const noexcept;
        [[nodiscard]] Decimal abs() const noexcept;
        // locale-independent, без экспоненты. format_fixed дополняет
        // нулями, но не округляет: сначала вызови quantize при необходимости.
        [[nodiscard]] std::string to_string() const;
        [[nodiscard]] Result<std::string> format_fixed(unsigned scale) const;
        [[nodiscard]] Result<std::int64_t> to_scaled(unsigned scale,
            Rounding rounding = Rounding::exact) const;
        [[nodiscard]] bool operator==(const Decimal&) const noexcept = default;
        [[nodiscard]] std::strong_ordering operator<=>(const Decimal&) const;
    private:
        friend struct detail::Access;
        std::array<std::uint64_t, 2> magnitude_{}; // little-endian limbs, не wire format.
        unsigned scale_ = 0;
        bool negative_ = false;
    };

    // Не перегружаем +, -, *, /: вызывающий код обязан обработать Result.
    [[nodiscard]] Result<Decimal> add(Decimal, Decimal);
    [[nodiscard]] Result<Decimal> subtract(Decimal, Decimal);
    [[nodiscard]] Result<Decimal> multiply(Decimal, Decimal); // Только точный результат.
    [[nodiscard]] Result<Decimal> multiply(Decimal, Decimal, unsigned scale, Rounding);
    [[nodiscard]] Result<Decimal> divide(Decimal, Decimal, unsigned scale, Rounding);
    [[nodiscard]] Result<Decimal> quantize(Decimal, unsigned scale, Rounding);
    // Округление к сетке step, например price tick 0.05, lot 0.00025.
    // step > 0. Результат является ТОЧНЫМ кратным step, а не только
    // числом с соответствующим количеством десятичных знаков.
    [[nodiscard]] Result<Decimal> quantize_step(Decimal, Decimal step, Rounding);
    [[nodiscard]] Result<bool> is_multiple(Decimal, Decimal step);
    // Accumulator шире Decimal: не теряем корректный итог из-за
    // промежуточного переполнения. Ограничиваем число элементов.
    inline constexpr std::size_t max_aggregate_count = 1'000'000;
    [[nodiscard]] Result<Decimal> sum(std::span<const Decimal>);
    [[nodiscard]] Result<Decimal> mean(std::span<const Decimal>, unsigned scale, Rounding);
}

namespace std
{
    template<> struct is_error_code_enum<qxs::decimal::Errc> : true_type {};
}
