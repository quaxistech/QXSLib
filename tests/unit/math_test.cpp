#include <qxs/math.hpp>
#include "math_test_support.hpp"
#include <bit>
#include <cmath>
#include <random>
#include <limits>

using namespace qxs::math;
using qxs_test::require;
using qxs_test::take;
namespace
{
    template<Integer T> void compare_result(const qxs::Result<T>& actual,long long reference,std::string_view label)
    {
        const bool fit=reference>=static_cast<long long>(std::numeric_limits<T>::min()) &&
            reference<=static_cast<long long>(std::numeric_limits<T>::max());
        require(bool(actual)==fit,label);
        if (fit) require(static_cast<long long>(*actual)==reference,label);
    }
    template<Integer T> void exhaustive_small()
    {
        const auto lo=static_cast<int>(std::numeric_limits<T>::min()),hi=static_cast<int>(std::numeric_limits<T>::max());
        for (int a=lo;a<=hi;++a)
            for (int b=lo;b<=hi;++b)
            {
                const auto x=static_cast<T>(a),y=static_cast<T>(b);
                compare_result(checked_add(x,y),a+b,"exhaustive add");
                compare_result(checked_subtract(x,y),a-b,"exhaustive subtract");
                compare_result(checked_multiply(x,y),a*b,"exhaustive multiply");
                if (b==0) require(!checked_divide(x,y) && !checked_remainder(x,y),"zero denominator");
                else
                {
                    compare_result(checked_divide(x,y),a/b,"exhaustive divide");
                    if (std::is_signed_v<T> && a==lo && b==-1) require(!checked_remainder(x,y),"signed remainder overflow");
                    else compare_result(checked_remainder(x,y),a%b,"exhaustive remainder");
                }
            }
    }
    // GCC/Clang builtins служат независимым reference для wide integers.
    // Production math не использует extensions; на другом compiler
    // останутся exhaustive tests и явно заданные граничные случаи.
    template<Integer T> void wide()
    {
#if defined(__GNUC__) || defined(__clang__)
        std::mt19937_64 rng(9371);
        for (int i=0;i<20000;++i)
        {
            const T a=std::bit_cast<T>(rng()),b=std::bit_cast<T>(rng());
            T expected{};
            const bool add_overflow=__builtin_add_overflow(a,b,&expected);
            auto add=checked_add(a,b); require(bool(add)!=add_overflow,"wide add status");
            if (add) require(*add==expected,"wide add result");
            const bool sub_overflow=__builtin_sub_overflow(a,b,&expected);
            auto sub=checked_subtract(a,b); require(bool(sub)!=sub_overflow,"wide sub status");
            if (sub) require(*sub==expected,"wide sub result");
            const bool mul_overflow=__builtin_mul_overflow(a,b,&expected);
            auto mul=checked_multiply(a,b); require(bool(mul)!=mul_overflow,"wide mul status");
            if (mul) require(*mul==expected,"wide mul result");
        }
#endif
        const T max=std::numeric_limits<T>::max(),min=std::numeric_limits<T>::min();
        require(!checked_add(max,T{1}) && !checked_subtract(min,T{1}) && !checked_multiply(max,T{2}),"wide edges");
        if constexpr (std::is_signed_v<T>)
        {
            require(!checked_divide(min,T{-1}) && !checked_remainder(min,T{-1}) && !checked_abs(min),"wide signed min");
            require(take(checked_multiply(min,T{1}),"min times 1")==min,"min product");
            require(take(checked_power(T{-2},63),"negative power")==min,"negative power min");
        }
    }
    void near(long double a,long double b,long double tolerance,std::string_view label)
    { require(std::fabs(a-b)<=tolerance,label); }
    void stats()
    {
        using V=Variance;
        Moments m,left,right;
        require(!m.mean() && !m.minimum() && !m.maximum() && !m.variance(V::population),"empty moments");
        for (int i=1;i<=5;++i)
        {
            const long double x=1'000'000'000'000'000.0L+i;
            take(m.add(x),"welford");
            take((i<=2?left:right).add(x),"partition");
        }
        near(*m.mean(),1'000'000'000'000'003.0L,0,"large offset mean");
        near(take(m.variance(V::population),"population"),2,1e-12L,"population variance");
        near(take(m.variance(V::sample),"sample"),2.5L,1e-12L,"sample variance");
        near(take(m.stddev(V::population),"stddev"),std::sqrt(2.0L),1e-12L,"stddev");
        require(*m.minimum()==1'000'000'000'000'001.0L && *m.maximum()==1'000'000'000'000'005.0L,"min max");
        take(left.merge(right),"Chan merge");
        require(left.count()==m.count(),"merge count");
        near(*left.mean(),*m.mean(),0,"merged mean");
        near(take(left.variance(V::population),"merged var"),2,1e-12L,"merged variance");
        take(left.merge(left),"self merge"); require(left.count()==10,"self count");
        near(take(left.variance(V::population),"self var"),2,1e-12L,"self merge variance");
        const auto n=m.count();
        require(!m.add(std::numeric_limits<long double>::infinity()) &&
            !m.add(std::numeric_limits<long double>::quiet_NaN()) &&
            !m.add(std::numeric_limits<long double>::max()),"nonfinite/overflow");
        require(m.count()==n && *m.mean()==1'000'000'000'000'003.0L,"strong guarantee");
        Moments one; take(one.add(4),"single"); require(!one.variance(V::sample) && take(one.variance(V::population),"single population")==0,"single");
        require(!one.variance(static_cast<V>(99)),"invalid variance kind");
        for (int i=0;i<39;++i) take(one.merge(one),"doubling accumulator");
        const auto count=one.count(); require(!one.merge(one) && one.count()==count,"max count");
        Covariance c,ca,cb;
        require(!c.correlation() && !c.slope() && !c.covariance(V::sample),"empty covariance");
        for (int x=1;x<=10;++x)
        {
            const long double y=5-3*x;
            take(c.add(x,y),"covariance add"); take((x<=4?ca:cb).add(x,y),"covariance partition");
        }
        near(take(c.correlation(),"correlation"),-1,1e-12L,"negative correlation");
        near(take(c.slope(),"slope"),-3,1e-12L,"slope result");
        near(take(c.intercept(),"intercept"),5,1e-12L,"intercept result");
        near(take(c.covariance(V::population),"covariance"),-24.75L,1e-12L,"covariance result");
        take(ca.merge(cb),"covariance merge"); near(take(ca.correlation(),"merged correlation"),-1,1e-12L,"merged rho");
        require(!c.add(1,std::numeric_limits<long double>::infinity()) && c.count()==10,"covariance invalid");
        Covariance constant; take(constant.add(1,2),"constant 1"); take(constant.add(1,3),"constant 2");
        require(!constant.correlation() && !constant.slope(),"constant x undefined");
        require(!Ema::create(0) && !Ema::create(1.1L) && !Ema::from_period(0),"invalid EMA");
        auto ema=take(Ema::from_period(3),"ema"); require(!ema.value(),"EMA uninitialized");
        near(take(ema.add(10),"EMA first"),10,0,"EMA initial");
        near(take(ema.add(20),"EMA second"),15,0,"EMA second");
        near(take(ema.add(5),"EMA third"),10,0,"EMA third");
        require(!ema.add(std::numeric_limits<long double>::quiet_NaN()) && *ema.value()==10,"EMA invalid strong guarantee");
        require(!RollingMoments::create(0) && !RollingMoments::create(RollingMoments::max_window+1),"window size");
        auto window=take(RollingMoments::create(3),"window");
        require(take(window.snapshot(),"empty window").count()==0,"empty snapshot");
        for(int i=1;i<=5;++i) take(window.add(i),"window add");
        auto w=take(window.snapshot(),"window snapshot");
        require(w.count()==3 && *w.mean()==4 && *w.minimum()==3 && *w.maximum()==5,"ring wrap");
        near(take(w.variance(V::population),"window variance"),2.0L/3,1e-12L,"window variance");
        auto moved=std::move(window); require(!window.add(1) && !window.snapshot() && moved.size()==3,"moved window");
    }
    void test()
    {
        exhaustive_small<std::int8_t>(); exhaustive_small<std::uint8_t>();
        wide<std::int64_t>(); wide<std::uint64_t>();
        require(!checked_cast<std::uint64_t>(-1) && !checked_cast<std::int32_t>(UINT64_MAX) &&
            take(checked_cast<std::int8_t>(127),"narrowing")==127,"checked cast");
        require(take(checked_power(2,10),"power")==1024 && !checked_power(2,31) &&
            take(checked_power(0,0),"zero exponent")==1,"checked power");
        stats();
    }
}
int main() { return qxs_test::run("Math",test); }
