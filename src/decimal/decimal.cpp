#include <qxs/decimal.hpp>
#include <boost/multiprecision/cpp_int.hpp>
#include <algorithm>
#include <limits>

namespace qxs::decimal
{
    namespace mp = boost::multiprecision;
    namespace
    {
        // 38+76 = 114 десятичных цифр — верхняя граница промежуточного
        // числителя деления; 512 bits дают >154 десятичных цифр.
        // checked запрещает modulo wrap; void исключает динамическое
        // выделение памяти для самого целого; et_off — без expression templates.
        using Int = mp::number<mp::cpp_int_backend<512, 512, mp::signed_magnitude,
            mp::checked, void>, mp::et_off>;

        class Category final : public std::error_category
        {
        public:
            const char* name() const noexcept override { return "qxs.decimal"; }
            std::string message(int code) const override
            {
                switch (static_cast<Errc>(code))
                {
                    case Errc::invalid_format: return "Invalid decimal format";
                    case Errc::overflow: return "Decimal overflow";
                    case Errc::inexact: return "Rounding required";
                    case Errc::division_by_zero: return "Division by zero";
                }
                return "Unknown decimal error";
            }
        };
        std::unexpected<std::error_code> fail(Errc e) { return std::unexpected(make_error_code(e)); }
        std::unexpected<std::error_code> invalid()
        { return std::unexpected(std::make_error_code(std::errc::invalid_argument)); }
        // Степени вычисляются один раз. Верхняя граница 128 включает
        // максимально допустимую длину parse. Все индексы проверены
        // публичными функциями до вызова pow10.
        const Int& pow10(unsigned n)
        {
            static const auto powers = []
            {
                std::array<Int, 129> p{};
                p[0] = 1;
                for (std::size_t i = 1; i < p.size(); ++i) p[i] = p[i-1] * 10;
                return p;
            }();
            return powers[n];
        }
        bool valid(Rounding r)
        {
            switch (r)
            {
                case Rounding::exact: case Rounding::toward_zero:
                case Rounding::away_from_zero: case Rounding::floor:
                case Rounding::ceil: case Rounding::half_away:
                case Rounding::half_even: return true;
            }
            return false;
        }
        // Округление рационального числа в одной точке, без double rounding.
        // Делитель положителен; remainder неотрицателен благодаря делению
        // модулей. Затем восстанавливаем знак математического результата.
        Result<Int> rounded(Int n, Int d, Rounding r)
        {
            if (!valid(r)) return invalid();
            if (d == 0) return fail(Errc::division_by_zero);
            const bool negative = (n < 0) != (d < 0);
            if (n < 0) n = -n;
            if (d < 0) d = -d;
            Int q = n / d;
            const Int rem = n % d;
            if (rem != 0)
            {
                bool increase = false;
                switch (r)
                {
                    case Rounding::exact: return fail(Errc::inexact);
                    case Rounding::toward_zero: break;
                    case Rounding::away_from_zero: increase = true; break;
                    case Rounding::floor: increase = negative; break;
                    case Rounding::ceil: increase = !negative; break;
                    case Rounding::half_away: increase = rem * 2 >= d; break;
                    case Rounding::half_even:
                        increase = rem * 2 > d || (rem * 2 == d && q % 2 != 0); break;
                }
                if (increase) ++q;
            }
            return negative ? -q : q;
        }
    }
    std::error_code make_error_code(Errc e) noexcept { static const Category category; return {static_cast<int>(e), category}; }

    namespace detail
    {
        struct Access
        {
            static Int coefficient(Decimal a)
            {
                Int x = a.magnitude_[1];
                x <<= 64;
                x += a.magnitude_[0];
                return a.negative_ ? -x : x;
            }
            static Int at(Decimal a, unsigned scale)
            { return coefficient(a) * pow10(scale - a.scale_); }
            // Сначала нормализация, затем проверка пределов: 10^38
            // с scale=1 может быть корректным результатом 10^37.
            static Result<Decimal> make(Int x, unsigned scale)
            {
                Decimal result;
                if (x == 0) return result;
                result.negative_ = x < 0;
                if (x < 0) x = -x;
                while (scale != 0 && x % 10 == 0) { x /= 10; --scale; }
                if (scale > Decimal::max_scale || x >= pow10(Decimal::max_digits))
                    return fail(Errc::overflow);
                result.scale_ = scale;
                const Int mask = (Int(1) << 64) - 1;
                result.magnitude_[0] = (x & mask).convert_to<std::uint64_t>();
                result.magnitude_[1] = (x >> 64).convert_to<std::uint64_t>();
                return result;
            }
        };
    }
    using detail::Access;

    Result<Decimal> Decimal::parse(std::string_view s)
    {
        if (s.empty()) return fail(Errc::invalid_format);
        if (s.size() > max_input_bytes) return fail(Errc::overflow);
        bool negative = false;
        if (s.front() == '-' || s.front() == '+')
        { negative = s.front() == '-'; s.remove_prefix(1); }
        // Строгая ASCII грамматика: [+-]?[0-9]+(\.[0-9]+)?
        // Не принимаем пробелы, e/E, NaN, Inf, locale separators.
        if (s.empty() || s.front() < '0' || s.front() > '9') return fail(Errc::invalid_format);
        Int n = 0;
        unsigned scale = 0;
        bool point = false;
        for (const char c : s)
        {
            if (c == '.' && !point) { point = true; continue; }
            if (c < '0' || c > '9') return fail(Errc::invalid_format);
            n *= 10;
            n += static_cast<unsigned>(c - '0');
            if (point) ++scale;
        }
        if (point && scale == 0) return fail(Errc::invalid_format);
        return Access::make(negative ? -n : n, scale);
    }
    Result<Decimal> Decimal::from_scaled(std::int64_t x, unsigned scale)
    {
        if (scale > max_scale) return invalid();
        // Не вычисляем -INT64_MIN в int64_t.
        return Access::make(Int(x), scale);
    }
    Decimal Decimal::negated() const noexcept
    { Decimal x = *this; if (!x.is_zero()) x.negative_ = !x.negative_; return x; }
    Decimal Decimal::abs() const noexcept { Decimal x = *this; x.negative_ = false; return x; }

    namespace
    {
        std::string format(Int n, unsigned scale)
        {
            const bool negative = n < 0;
            if (negative) n = -n;
            std::string s = n.str(0, std::ios_base::fmtflags(0));
            if (scale != 0)
            {
                if (s.size() <= scale) s.insert(0, static_cast<std::size_t>(scale) + 1 - s.size(), '0');
                s.insert(s.size() - scale, 1, '.');
            }
            if (negative) s.insert(0, 1, '-');
            return s;
        }
        // Приведение коэффициента к требуемому scale, ещё без сужения
        // к Decimal. Например, format_fixed может законно добавить 38 нулей.
        Result<Int> rescale(Int n, unsigned from, unsigned to, Rounding r)
        {
            if (to > Decimal::max_scale || !valid(r)) return invalid();
            if (to >= from) return n * pow10(to - from);
            return rounded(n, pow10(from - to), r);
        }
        Result<Decimal> scaled(Int n, unsigned from, unsigned to, Rounding r)
        {
            auto v = rescale(n, from, to, r);
            if (!v) return std::unexpected(v.error());
            return Access::make(*v, to);
        }
    }
    std::string Decimal::to_string() const { return format(Access::coefficient(*this), scale_); }
    Result<std::string> Decimal::format_fixed(unsigned s) const
    {
        auto n = rescale(Access::coefficient(*this), scale_, s, Rounding::exact);
        if (!n) return std::unexpected(n.error());
        return format(*n, s);
    }
    Result<std::int64_t> Decimal::to_scaled(unsigned s, Rounding r) const
    {
        auto n = rescale(Access::coefficient(*this), scale_, s, r);
        if (!n) return std::unexpected(n.error());
        if (*n < std::numeric_limits<std::int64_t>::min() || *n > std::numeric_limits<std::int64_t>::max())
            return fail(Errc::overflow);
        return n->convert_to<std::int64_t>();
    }
    std::strong_ordering Decimal::operator<=>(const Decimal& b) const
    {
        const auto s = std::max(scale_, b.scale_);
        const auto x = Access::at(*this, s), y = Access::at(b, s);
        return x < y ? std::strong_ordering::less : x > y ? std::strong_ordering::greater : std::strong_ordering::equal;
    }
    Result<Decimal> add(Decimal a, Decimal b)
    {
        const auto s = std::max(a.scale(), b.scale());
        return Access::make(Access::at(a,s) + Access::at(b,s), s);
    }
    Result<Decimal> subtract(Decimal a, Decimal b) { return add(a,b.negated()); }
    Result<Decimal> multiply(Decimal a, Decimal b)
    { return Access::make(Access::coefficient(a) * Access::coefficient(b), a.scale()+b.scale()); }
    Result<Decimal> multiply(Decimal a, Decimal b, unsigned s, Rounding r)
    { return scaled(Access::coefficient(a) * Access::coefficient(b), a.scale()+b.scale(), s, r); }
    Result<Decimal> divide(Decimal a, Decimal b, unsigned s, Rounding r)
    {
        if (s > Decimal::max_scale || !valid(r)) return invalid();
        // a/b * 10^s = A * 10^(b.scale+s) / (B * 10^a.scale).
        auto x = rounded(Access::coefficient(a) * pow10(b.scale()+s), Access::coefficient(b) * pow10(a.scale()), r);
        if (!x) return std::unexpected(x.error());
        return Access::make(*x, s);
    }
    Result<Decimal> quantize(Decimal a, unsigned s, Rounding r)
    { return scaled(Access::coefficient(a), a.scale(), s, r); }
    Result<Decimal> quantize_step(Decimal a, Decimal step, Rounding r)
    {
        if (step <= Decimal{}) return invalid();
        const auto s = std::max(a.scale(), step.scale());
        auto n = rounded(Access::at(a,s), Access::at(step,s), r);
        if (!n) return std::unexpected(n.error());
        return Access::make(*n * Access::coefficient(step), step.scale());
    }
    Result<bool> is_multiple(Decimal a, Decimal step)
    {
        if (step <= Decimal{}) return invalid();
        const auto s = std::max(a.scale(),step.scale());
        return Access::at(a,s) % Access::at(step,s) == 0;
    }
    Result<Decimal> sum(std::span<const Decimal> a)
    {
        if (a.size() > max_aggregate_count) return fail(Errc::overflow);
        Int n = 0;
        for (const auto x : a) n += Access::at(x, Decimal::max_scale);
        return Access::make(n, Decimal::max_scale);
    }
    Result<Decimal> mean(std::span<const Decimal> a, unsigned s, Rounding r)
    {
        if (a.empty() || s > Decimal::max_scale || !valid(r)) return invalid();
        if (a.size() > max_aggregate_count) return fail(Errc::overflow);
        Int n = 0;
        for (const auto x : a) n += Access::at(x, Decimal::max_scale);
        auto x = rounded(n, Int(a.size()) * pow10(Decimal::max_scale - s), r);
        if (!x) return std::unexpected(x.error());
        return Access::make(*x, s);
    }
}
