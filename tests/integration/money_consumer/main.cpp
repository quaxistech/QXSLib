#include <qxs/money.hpp>
int main()
{
    // Decimal автоматически доступен через PUBLIC dependency Money.
    using namespace qxs::money;
    auto usd=Asset::parse("USD"), btc=Asset::parse("BTC");
    auto unit=Decimal::parse("0.01"), value=Decimal::parse("50000");
    if (!usd || !btc || !unit || !value) return 1;
    auto price=Price::create(*btc,*usd,*value);
    if (!price) return 1;
    auto total=price->to_quote(Money(*btc,*unit),2,Rounding::exact);
    return total && total->asset()==*usd && total->amount().to_string()=="500" ? 0 : 1;
}
