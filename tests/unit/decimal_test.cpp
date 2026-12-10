#include <qxs/decimal.hpp>
#include "math_test_support.hpp"
#include <array>
#include <limits>

using namespace qxs::decimal;
using qxs_test::require;
using qxs_test::take;
namespace
{
    Decimal d(std::string_view s) { return take(Decimal::parse(s),"parse test decimal"); }
    void equals(qxs::Result<Decimal> x,std::string_view expected,std::string_view label)
    { require(take(std::move(x),label)==d(expected),label); }
    void err(const qxs::Result<Decimal>& x,Errc e,std::string_view label)
    { qxs_test::error(x,make_error_code(e),label); }
    void unit()
    {
        using R=Rounding;
        const auto max=d("99999999999999999999999999999999999999");
        const auto tiny=d("0.00000000000000000000000000000000000001");
        require(tiny.scale()==38,"scale limit");
        require(d("+0001.230000").to_string()=="1.23","canonical parse");
        require(d("-0000.00")==Decimal{} && !d("-0").negative(),"canonical zero");
        require(d("-1.0").negated()==d("1") && d("-1.2").abs()==d("1.2"),"sign operations");
        require(d("0.0").negated()==Decimal{} && !d("0").negated().negative(),"negative zero absent");
        for (const std::string_view s : {"", "-", "+", "1.", ".1", "1e2", " 1", "1 ", "1,2", "1..2", "NaN", "Inf", "--1", "\t1"})
            err(Decimal::parse(s),Errc::invalid_format,"strict grammar");
        err(Decimal::parse(std::string_view("1\0",2)),Errc::invalid_format,"embedded NUL");
        err(Decimal::parse("100000000000000000000000000000000000000"),Errc::overflow,"39 digits");
        err(Decimal::parse("0.000000000000000000000000000000000000001"),Errc::overflow,"39 scale");
        err(Decimal::parse(std::string(129,'0')),Errc::overflow,"input bound");
        require(d("1."+std::string(100,'0'))==d("1"),"canonical trailing zeros");
        require(d(std::string(127,'0')+"1")==d("1"),"leading zero bound");
        require(d("1.000")==d("1") && d("0.1")<d("0.11") && d("-0.1")>d("-0.11"),"ordering");
        require(max>tiny && max.negated()<tiny.negated(),"wide ordering");
        require(take(d("-1.23").format_fixed(5),"fixed")=="-1.23000","fixed negative");
        require(take(max.format_fixed(38),"wide format").size()==77,"wide format no false overflow");
        require(!d("1.23").format_fixed(1) && !d("1").format_fixed(39),"fixed rejects rounding and scale");
        constexpr auto min64=std::numeric_limits<std::int64_t>::min();
        constexpr auto max64=std::numeric_limits<std::int64_t>::max();
        require(take(take(Decimal::from_scaled(min64,10),"from min64").to_scaled(10),"to min64")==min64,"int64 minimum");
        require(take(take(Decimal::from_scaled(max64,18),"from max64").to_scaled(18),"to max64")==max64,"int64 maximum");
        require(!Decimal::from_scaled(0,39) && !max.to_scaled(0),"scaled invalid/overflow");
        require(take(d("-1.25").to_scaled(1,R::half_even),"scaled round")==-12,"scaled half even");
        require(take(d("20").to_scaled(10),"ticks")==200000000000LL,"20 USD ticks");
        equals(add(d("0.1"),d("0.2")),"0.3","exact add");
        equals(subtract(d("1.01"),d("0.99")),"0.02","exact subtract");
        equals(add(max,max.negated()),"0","wide cancellation");
        err(add(max,d("1")),Errc::overflow,"addition overflow");
        err(add(max,tiny),Errc::overflow,"alignment overflow");
        equals(multiply(d("2.5"),d("0.4")),"1","exact multiplication normalize");
        err(multiply(tiny,tiny),Errc::overflow,"exact scale overflow");
        equals(multiply(tiny,tiny,38,R::ceil),tiny.to_string(),"rounded underflow to minimum");
        equals(multiply(tiny,tiny,38,R::half_even),"0","rounded underflow zero");
        equals(multiply(max,d("0.99999999999999999999999999999999999999"),0,R::ceil),max.to_string(),"wide product rounded");
        // Невозможно представить результат 10^38. В соседнем тесте
        // точное произведение помещается только после нормализации.
        err(multiply(max,d("2")),Errc::overflow,"product overflow");
        equals(multiply(d("10000000000000000000"),d("0.0000000000000000001")),"1","wide exact product");
        equals(divide(d("1"),d("8"),3,R::exact),"0.125","exact division");
        err(divide(d("1"),d("3"),10,R::exact),Errc::inexact,"division inexact");
        err(divide(d("1"),Decimal{},2,R::floor),Errc::division_by_zero,"division by zero");
        equals(divide(d("1"),d("3"),38,R::half_even),"0.33333333333333333333333333333333333333","38 digit division");
        equals(divide(tiny,tiny,38,R::exact),"1","wide divide canonical");
        err(divide(max,tiny,38,R::exact),Errc::overflow,"large ratio");
        equals(divide(d("-1"),d("-6"),2,R::ceil),"0.17","two negative division");
        const std::array modes{R::toward_zero,R::away_from_zero,R::floor,R::ceil,R::half_away,R::half_even};
        const std::array<std::string_view,6> pos{"1.2","1.3","1.2","1.3","1.3","1.2"};
        const std::array<std::string_view,6> neg{"-1.2","-1.3","-1.3","-1.2","-1.3","-1.2"};
        for (std::size_t i=0;i<modes.size();++i)
        {
            equals(quantize(d("1.25"),1,modes[i]),pos[i],"positive tie");
            equals(quantize(d("-1.25"),1,modes[i]),neg[i],"negative tie");
        }
        equals(quantize(d("1.35"),1,R::half_even),"1.4","odd tie");
        equals(quantize(d("-0.001"),2,R::ceil),"0","ceil near zero");
        equals(quantize(d("0.00501"),2,R::half_even),"0.01","round once");
        err(quantize(d("1.01"),1,R::exact),Errc::inexact,"quantize exact");
        require(!quantize(d("1"),39,R::exact) && !quantize(d("1"),2,static_cast<R>(99)),"invalid rounding/scale");
        equals(quantize_step(d("1.024"),d("0.05"),R::half_even),"1","tick nearest");
        equals(quantize_step(d("1.025"),d("0.05"),R::half_even),"1","tick half even");
        equals(quantize_step(d("-1.01"),d("0.05"),R::floor),"-1.05","negative tick floor");
        equals(quantize_step(d("0.0019"),d("0.00025"),R::floor),"0.00175","lot step");
        require(take(is_multiple(d("-1.05"),d("0.05")),"multiple") && !take(is_multiple(d("1.01"),d("0.05")),"nonmultiple"),"grid");
        require(!is_multiple(d("1"),Decimal{}) && !quantize_step(d("1"),d("-1"),R::ceil),"invalid step");
        const std::array values{max,max,max.negated(),max.negated(),d("0.15")};
        equals(sum(values),"0.15","sum wide cancellation");
        const std::array large_mean{max,max};
        equals(mean(large_mean,0,R::exact),max.to_string(),"mean wide accumulator");
        equals(sum({}),"0","empty sum");
        require(!mean({},2,R::exact),"empty mean");
        equals(mean(std::array{d("1"),d("2"),d("2")},3,R::half_even),"1.667","mean rounding");
    }
    // Независимый Python oracle использует Fraction (точная рациональная
    // арифметика), а не Boost.Multiprecision. Протокол только тестовый:
    // op a b scale mode; один канонический результат или ERR:code.
    int oracle()
    {
        std::string op,a,b;
        unsigned scale=0,mode=0;
        while (std::cin>>op>>a>>b>>scale>>mode)
        {
            const auto x=d(a), y=d(b); const auto r=static_cast<Rounding>(mode);
            qxs::Result<Decimal> out;
            if (op=="add") out=add(x,y);
            else if (op=="sub") out=subtract(x,y);
            else if (op=="mul") out=multiply(x,y);
            else if (op=="mulround") out=multiply(x,y,scale,r);
            else if (op=="div") out=divide(x,y,scale,r);
            else if (op=="quant") out=quantize(x,scale,r);
            else if (op=="step") out=quantize_step(x,y,r);
            else return 2;
            if (out) std::cout<<out->to_string()<<'\n';
            else if (out.error().category()==make_error_code(Errc::overflow).category()) std::cout<<"ERR:"<<out.error().value()<<'\n';
            else std::cout<<"ERR:argument\n";
        }
        return std::cin.eof()?0:2;
    }
}
int main(int argc,char** argv)
{
    if (argc==2 && std::string_view(argv[1])=="--oracle")
    {
        try { return oracle(); } catch (const std::exception& e) { std::cerr<<e.what()<<'\n'; return 1; }
    }
    return qxs_test::run("Decimal",unit);
}
