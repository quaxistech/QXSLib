#include <qxs/money.hpp>
#include <algorithm>

namespace qxs::money
{
    namespace
    {
        class Category final : public std::error_category
        {
        public:
            const char* name() const noexcept override { return "qxs.money"; }
            std::string message(int code) const override
            {
                switch (static_cast<Errc>(code))
                {
                    case Errc::asset_mismatch: return "Asset mismatch";
                    case Errc::invalid_asset: return "Invalid asset identifier";
                    case Errc::invalid_price: return "Invalid price";
                }
                return "Unknown money error";
            }
        };
        std::unexpected<std::error_code> fail(Errc e) { return std::unexpected(make_error_code(e)); }
        bool alnum(char c) noexcept
        { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'); }
        Result<Money> wrap(Asset asset, Result<Decimal> result)
        {
            if (!result) return std::unexpected(result.error());
            return Money(asset, *result);
        }
    }
    std::error_code make_error_code(Errc e) noexcept { static const Category category; return {static_cast<int>(e),category}; }
    Result<Asset> Asset::parse(std::string_view s) noexcept
    {
        if (s.empty() || s.size() > max_bytes || !alnum(s.front())) return fail(Errc::invalid_asset);
        for (const char c : s)
            if (!alnum(c) && c != ':' && c != '.' && c != '-' && c != '_') return fail(Errc::invalid_asset);
        Asset asset;
        std::copy(s.begin(),s.end(),asset.data_.begin());
        asset.size_ = s.size();
        return asset;
    }
    Result<Money> add(const Money& a,const Money& b)
    {
        if (a.asset() != b.asset()) return fail(Errc::asset_mismatch);
        return wrap(a.asset(),decimal::add(a.amount(),b.amount()));
    }
    Result<Money> subtract(const Money& a,const Money& b)
    {
        if (a.asset() != b.asset()) return fail(Errc::asset_mismatch);
        return wrap(a.asset(),decimal::subtract(a.amount(),b.amount()));
    }
    Result<std::strong_ordering> compare(const Money& a,const Money& b)
    {
        if (a.asset() != b.asset()) return fail(Errc::asset_mismatch);
        return a.amount() <=> b.amount();
    }
    Result<Money> scale(const Money& m,Decimal factor,unsigned digits,Rounding r)
    { return wrap(m.asset(),decimal::multiply(m.amount(),factor,digits,r)); }
    Result<Money> quantize(const Money& m,unsigned digits,Rounding r)
    { return wrap(m.asset(),decimal::quantize(m.amount(),digits,r)); }
    Result<Money> quantize_step(const Money& m,Decimal step,Rounding r)
    { return wrap(m.asset(),decimal::quantize_step(m.amount(),step,r)); }
    Result<Price> Price::create(Asset base,Asset quote,Decimal amount)
    {
        if (base == quote || amount <= Decimal{}) return fail(Errc::invalid_price);
        return Price(base,quote,amount);
    }
    Result<Money> Price::to_quote(const Money& m,unsigned digits,Rounding r) const
    {
        if (m.asset() != base_) return fail(Errc::asset_mismatch);
        return wrap(quote_,decimal::multiply(m.amount(),amount_,digits,r));
    }
    Result<Money> Price::to_base(const Money& m,unsigned digits,Rounding r) const
    {
        if (m.asset() != quote_) return fail(Errc::asset_mismatch);
        return wrap(base_,decimal::divide(m.amount(),amount_,digits,r));
    }
    Decimal rate_from_bps(std::int64_t bps)
    {
        // Любой int64_t при scale=4 заведомо помещается в Decimal (38 цифр).
        return decimal::Decimal::from_scaled(bps,4).value();
    }
    Result<Money> fee(const Money& m,Decimal rate,unsigned digits,Rounding r)
    {
        if (m.amount().negative() || rate.negative())
            return std::unexpected(std::make_error_code(std::errc::invalid_argument));
        return scale(m,rate,digits,r);
    }
}
