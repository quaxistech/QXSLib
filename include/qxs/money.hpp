#pragma once

#include <qxs/decimal.hpp>
#include <array>
#include <string_view>

namespace qxs::money
{
    using decimal::Decimal;
    using decimal::Rounding;

    enum class Errc { asset_mismatch = 1, invalid_asset, invalid_price };
    [[nodiscard]] std::error_code make_error_code(Errc) noexcept;

    // Идентификатор актива — локальный канонический ID приложения, а не
    // автоматическое отождествление тикеров. Например, USDT:TRON и
    // USDT:ETH могут быть разными активами. Регистр значим; метаданные,
    // сеть, адрес контракта, tick/lot принадлежат каталогу приложения.
    // Храним короткий ID без heap; move/copy не меняют исходное значение.
    class Asset final
    {
    public:
        static constexpr std::size_t max_bytes = 64;
        [[nodiscard]] static Result<Asset> parse(std::string_view) noexcept;
        [[nodiscard]] std::string_view name() const noexcept { return {data_.data(), size_}; }
        [[nodiscard]] bool operator==(const Asset&) const noexcept = default;
        [[nodiscard]] auto operator<=>(const Asset& b) const noexcept { return name() <=> b.name(); }
    private:
        Asset() = default;
        std::array<char,max_bytes> data_{};
        std::size_t size_ = 0;
    };

    // Отрицательные суммы разрешены: PnL, обязательства, проводки.
    // Правила доступного баланса и лимиты принадлежат бизнес-логике.
    class Money final
    {
    public:
        Money(Asset asset, Decimal amount) noexcept : asset_(asset), amount_(amount) {}
        [[nodiscard]] const Asset& asset() const noexcept { return asset_; }
        [[nodiscard]] Decimal amount() const noexcept { return amount_; }
        [[nodiscard]] bool operator==(const Money&) const noexcept = default;
    private:
        Asset asset_;
        Decimal amount_;
    };

    [[nodiscard]] Result<Money> add(const Money&, const Money&);
    [[nodiscard]] Result<Money> subtract(const Money&, const Money&);
    [[nodiscard]] Result<std::strong_ordering> compare(const Money&, const Money&);
    [[nodiscard]] Result<Money> scale(const Money&, Decimal factor, unsigned digits, Rounding);
    [[nodiscard]] Result<Money> quantize(const Money&, unsigned digits, Rounding);
    [[nodiscard]] Result<Money> quantize_step(const Money&, Decimal step, Rounding);

    // Цена — количество quote за одну единицу base. Направление нельзя
    // случайно поменять: to_quote принимает только base, to_base — quote.
    // Цена строго положительна; ни floating-point, ни автоматического
    // округления промежуточного произведения. Политика rounding явно
    // задаётся при каждом вычислении, например floor для допустимого lot.
    class Price final
    {
    public:
        [[nodiscard]] static Result<Price> create(Asset base, Asset quote, Decimal amount);
        [[nodiscard]] const Asset& base() const noexcept { return base_; }
        [[nodiscard]] const Asset& quote() const noexcept { return quote_; }
        [[nodiscard]] Decimal amount() const noexcept { return amount_; }
        [[nodiscard]] Result<Money> to_quote(const Money&, unsigned digits, Rounding) const;
        [[nodiscard]] Result<Money> to_base(const Money&, unsigned digits, Rounding) const;
    private:
        Price(Asset base, Asset quote, Decimal amount) noexcept : base_(base), quote_(quote), amount_(amount) {}
        Asset base_, quote_;
        Decimal amount_;
    };

    // 1 basis point = 0.0001 (доля, а не процент). Комиссия считается
    // от неотрицательного notional и неотрицательной доли. Cashback и
    // rebates — отдельные знаковые проводки приложения.
    [[nodiscard]] Decimal rate_from_bps(std::int64_t bps);
    [[nodiscard]] Result<Money> fee(const Money& notional, Decimal rate, unsigned digits, Rounding);
}
namespace std
{
    template<> struct is_error_code_enum<qxs::money::Errc> : true_type {};
}
