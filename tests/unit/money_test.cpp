#include <qxs/money.hpp>
#include "math_test_support.hpp"
#include <limits>

using namespace qxs::money;
using qxs_test::take;
using qxs_test::require;
namespace
{
    Decimal d(std::string_view s) { return take(Decimal::parse(s),"decimal"); }
    Asset a(std::string_view s) { return take(Asset::parse(s),"asset"); }
    void test()
    {
        const auto btc=a("BTC"), usdt=a("USDT"), tron=a("USDT:TRON"), eth=a("USDT:ETH");
        require(tron!=eth && a("usdt")!=usdt,"explicit asset identity");
        require(a(std::string(64,'X')).name().size()==64,"asset maximum");
        for (const std::string_view s : {"", " X", "X/Y", "X Y", ".X", "-X", "X%20", "X\n"})
            require(!Asset::parse(s),"reject invalid asset");
        require(!Asset::parse(std::string(65,'A')) && !Asset::parse(std::string_view("X\0Y",3)),"asset bound/NUL");
        const Money amount(btc,d("0.00015"));
        const auto price=take(Price::create(btc,usdt,d("60000.05")),"price");
        require(!Price::create(btc,btc,d("1")) && !Price::create(btc,usdt,Decimal{}) && !Price::create(btc,usdt,d("-1")),"invalid price");
        const auto notional=take(price.to_quote(amount,8,Rounding::exact),"notional");
        require(notional.asset()==usdt && notional.amount()==d("9.0000075"),"quote calculation");
        require(take(price.to_base(notional,8,Rounding::exact),"base")==amount,"reverse conversion");
        require(!price.to_quote(notional,8,Rounding::floor) && !price.to_base(amount,8,Rounding::floor),"wrong direction");
        require(!add(notional,amount) && !subtract(notional,amount) && !compare(notional,amount),"unit mismatch");
        require(!add(Money(tron,d("1")),Money(eth,d("1"))),"chain identity mismatch");
        require(take(add(Money(usdt,d("10")),Money(usdt,d("-12"))),"balance").amount()==d("-2"),"negative balance");
        require(take(subtract(Money(usdt,d("10")),Money(usdt,d("12"))),"pnl").amount()==d("-2"),"negative pnl");
        require(take(compare(Money(usdt,d("1")),Money(usdt,d("2"))),"compare")==std::strong_ordering::less,"compare same asset");
        require(rate_from_bps(10)==d("0.001") && rate_from_bps(1)==d("0.0001"),"basis points");
        require(rate_from_bps(std::numeric_limits<std::int64_t>::min()).negative(),"bps int64 min");
        require(take(fee(notional,rate_from_bps(10),8,Rounding::ceil),"fee").amount()==d("0.00900001"),"fee rounding");
        require(!fee(notional,d("-0.01"),8,Rounding::ceil) && !fee(Money(usdt,d("-1")),d("0.01"),8,Rounding::ceil),"fee policy");
        require(take(quantize_step(amount,d("0.0001"),Rounding::floor),"lot").amount()==d("0.0001"),"lot size");
        require(take(quantize(notional,2,Rounding::ceil),"cent").amount()==d("9.01"),"money quantize");
        const Money huge(usdt,d("99999999999999999999999999999999999999"));
        require(!add(huge,Money(usdt,d("1"))) && !scale(huge,d("2"),0,Rounding::exact),"money overflow");
    }
}
int main() { return qxs_test::run("Money",test); }
