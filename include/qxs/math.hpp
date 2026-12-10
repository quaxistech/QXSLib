#pragma once

#include <qxs/result.hpp>
#include <concepts>
#include <cstdint>
#include <limits>
#include <optional>
#include <type_traits>
#include <utility>
#include <vector>

namespace qxs::math
{
    // Проверяемая целочисленная арифметика без расширений __int128 и
    // без вычисления signed overflow. Функции шаблонные: определены
    // в header, чтобы компилятор мог создать специализацию для T.
    // bool и символьные типы не являются числами этого интерфейса.
    // signed/unsigned char разрешены как восьмибитные целые.
    template<class T>
    concept Integer = std::integral<T> && !std::same_as<T,bool> &&
        !std::same_as<T,char> && !std::same_as<T,wchar_t> &&
        !std::same_as<T,char8_t> && !std::same_as<T,char16_t> && !std::same_as<T,char32_t> &&
        std::same_as<T,std::remove_cv_t<T>>;

    namespace detail
    {
        inline std::unexpected<std::error_code> overflow() noexcept
        { return std::unexpected(std::make_error_code(std::errc::value_too_large)); }
        inline std::unexpected<std::error_code> domain() noexcept
        { return std::unexpected(std::make_error_code(std::errc::argument_out_of_domain)); }
    }
    template<Integer T> [[nodiscard]] Result<T> checked_add(T a,T b) noexcept
    {
        constexpr T hi = std::numeric_limits<T>::max(), lo = std::numeric_limits<T>::min();
        if constexpr (std::is_unsigned_v<T>)
        { if (a > hi-b) return detail::overflow(); }
        else if ((b > 0 && a > hi-b) || (b < 0 && a < lo-b)) return detail::overflow();
        return static_cast<T>(a+b);
    }
    template<Integer T> [[nodiscard]] Result<T> checked_subtract(T a,T b) noexcept
    {
        constexpr T hi = std::numeric_limits<T>::max(), lo = std::numeric_limits<T>::min();
        if constexpr (std::is_unsigned_v<T>)
        { if (a < b) return detail::overflow(); }
        else if ((b > 0 && a < lo+b) || (b < 0 && a > hi+b)) return detail::overflow();
        return static_cast<T>(a-b);
    }
    template<Integer T> [[nodiscard]] Result<T> checked_multiply(T a,T b) noexcept
    {
        constexpr T hi = std::numeric_limits<T>::max(), lo = std::numeric_limits<T>::min();
        if (a == 0 || b == 0) return T{0};
        if constexpr (std::is_unsigned_v<T>)
        { if (a > hi/b) return detail::overflow(); }
        else
        {
            // Деления выполняются только на ненулевые числа, и ни одно
            // не делит min на -1. Учитываем все четыре сочетания знаков.
            if (a > 0)
            { if ((b > 0 && a > hi/b) || (b < 0 && b < lo/a)) return detail::overflow(); }
            else if ((b > 0 && a < lo/b) || (b < 0 && a < hi/b)) return detail::overflow();
        }
        return static_cast<T>(a*b);
    }
    template<Integer T> [[nodiscard]] Result<T> checked_divide(T a,T b) noexcept
    {
        if (b == 0) return detail::domain();
        if constexpr (std::is_signed_v<T>)
            if (a == std::numeric_limits<T>::min() && b == T{-1}) return detail::overflow();
        return static_cast<T>(a/b);
    }
    template<Integer T> [[nodiscard]] Result<T> checked_remainder(T a,T b) noexcept
    {
        if (b == 0) return detail::domain();
        // В C++ min % -1 также UB, несмотря на математический ноль.
        if constexpr (std::is_signed_v<T>)
            if (a == std::numeric_limits<T>::min() && b == T{-1}) return detail::overflow();
        return static_cast<T>(a%b);
    }
    template<Integer T> [[nodiscard]] Result<T> checked_abs(T a) noexcept
    {
        if constexpr (std::is_signed_v<T>)
        {
            if (a == std::numeric_limits<T>::min()) return detail::overflow();
            if (a < 0) return static_cast<T>(-a);
        }
        return a;
    }
    template<Integer To,Integer From> [[nodiscard]] Result<To> checked_cast(From value) noexcept
    {
        // std::in_range из C++20 учитывает знаковые/беззнаковые границы,
        // не делая предварительного narrowing conversion.
        if (!std::in_range<To>(value)) return detail::overflow();
        return static_cast<To>(value);
    }
    template<Integer T> [[nodiscard]] Result<T> checked_power(T base,std::uint32_t exponent) noexcept
    {
        T result{1}; // В этом целочисленном API 0^0 = 1 (empty product).
        while (exponent != 0)
        {
            if ((exponent & 1U) != 0)
            {
                auto r = checked_multiply(result,base);
                if (!r) return r;
                result = *r;
            }
            exponent >>= 1;
            if (exponent != 0)
            {
                auto r = checked_multiply(base,base);
                if (!r) return r;
                base = *r;
            }
        }
        return result;
    }

    // Статистика — приближённая арифметика, отдельно от Decimal/Money.
    // long double выбран для промежуточной точности, но не обещает
    // битовую воспроизводимость между ABI/архитектурами. NaN и Inf
    // отклоняются. При ошибке accumulator не изменяется. Один владелец
    // или внешняя синхронизация; нет скрытого mutex на каждый sample.
    inline constexpr std::uint64_t max_samples = 1'000'000'000'000ULL;
    enum class Variance { population, sample };
    class Moments final
    {
    public:
        [[nodiscard]] Result<void> add(long double x) noexcept;
        [[nodiscard]] Result<void> merge(const Moments&) noexcept;
        [[nodiscard]] std::uint64_t count() const noexcept { return count_; }
        [[nodiscard]] std::optional<long double> mean() const noexcept;
        [[nodiscard]] std::optional<long double> minimum() const noexcept;
        [[nodiscard]] std::optional<long double> maximum() const noexcept;
        [[nodiscard]] Result<long double> variance(Variance kind) const noexcept;
        [[nodiscard]] Result<long double> stddev(Variance kind) const noexcept;
    private:
        std::uint64_t count_ = 0;
        long double mean_ = 0, m2_ = 0, min_ = 0, max_ = 0;
    };
    // Парные наблюдения: covariance, Pearson correlation, OLS slope.
    // При нулевой дисперсии correlation/slope не определены.
    class Covariance final
    {
    public:
        [[nodiscard]] Result<void> add(long double x,long double y) noexcept;
        [[nodiscard]] Result<void> merge(const Covariance&) noexcept;
        [[nodiscard]] std::uint64_t count() const noexcept { return count_; }
        [[nodiscard]] Result<long double> covariance(Variance kind) const noexcept;
        [[nodiscard]] Result<long double> correlation() const noexcept;
        [[nodiscard]] Result<long double> slope() const noexcept;
        [[nodiscard]] Result<long double> intercept() const noexcept;
    private:
        std::uint64_t count_ = 0;
        long double x_ = 0, y_ = 0, xx_ = 0, yy_ = 0, xy_ = 0;
    };
    // EMA с явно заданным alpha. Начальное значение — первый sample,
    // не искусственный ноль. period используется только для alpha=2/(n+1).
    class Ema final
    {
    public:
        [[nodiscard]] static Result<Ema> create(long double alpha) noexcept;
        [[nodiscard]] static Result<Ema> from_period(std::uint32_t period) noexcept;
        [[nodiscard]] Result<long double> add(long double sample) noexcept;
        [[nodiscard]] std::optional<long double> value() const noexcept { return value_; }
    private:
        explicit Ema(long double alpha) noexcept : alpha_(alpha) {}
        long double alpha_;
        std::optional<long double> value_;
    };
    // Ограниченное кольцевое окно. Добавление O(1), snapshot O(N).
    // Пересчитываем Welford в хронологическом порядке, не вычитаем
    // огромные суммы квадратов и не накапливаем drift rolling removal.
    class RollingMoments final
    {
    public:
        static constexpr std::size_t max_window = 1'000'000;
        [[nodiscard]] static Result<RollingMoments> create(std::size_t capacity);
        RollingMoments(RollingMoments&& other) noexcept;
        RollingMoments& operator=(RollingMoments&& other) noexcept;
        RollingMoments(const RollingMoments&) = delete;
        RollingMoments& operator=(const RollingMoments&) = delete;
        [[nodiscard]] Result<void> add(long double sample) noexcept;
        [[nodiscard]] Result<Moments> snapshot() const noexcept;
        [[nodiscard]] std::size_t size() const noexcept { return size_; }
        [[nodiscard]] std::size_t capacity() const noexcept { return samples_.size(); }
    private:
        explicit RollingMoments(std::size_t capacity) : samples_(capacity) {}
        std::vector<long double> samples_;
        std::size_t next_ = 0, size_ = 0;
    };
}
