#include <qxs/decimal.hpp>
int main()
{
    // Подключаем исключительно QXS::decimal; Boost types не нужны.
    auto a=qxs::decimal::Decimal::parse("0.1"), b=qxs::decimal::Decimal::parse("0.2");
    if (!a || !b) return 1;
    auto x=qxs::decimal::add(*a,*b);
    return x && x->to_string()=="0.3" ? 0 : 1;
}
