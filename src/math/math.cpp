#include <qxs/math.hpp>
#include <algorithm>
#include <cmath>
#include <new>

namespace qxs::math
{
    namespace
    {
        bool finite(long double x) noexcept { return std::isfinite(x); }
        auto invalid() noexcept { return std::unexpected(std::make_error_code(std::errc::invalid_argument)); }
        auto insufficient() noexcept { return std::unexpected(std::make_error_code(std::errc::no_message_available)); }
        Result<long double> denominator(std::uint64_t n,Variance kind) noexcept
        {
            if (kind != Variance::population && kind != Variance::sample) return invalid();
            if (n == 0 || (n == 1 && kind == Variance::sample)) return insufficient();
            return static_cast<long double>(n - (kind == Variance::sample ? 1U : 0U));
        }
        Result<long double> checked_real(long double x) noexcept
        { if (!finite(x)) return detail::overflow(); return x; }
    }
    Result<void> Moments::add(long double x) noexcept
    {
        if (!finite(x)) return invalid();
        if (count_ >= max_samples) return detail::overflow();
        if (count_ == 0) { count_=1; mean_=min_=max_=x; return {}; }
        // Welford: M2 = sum((x-mean)^2). Вычисляем кандидаты локально,
        // поэтому неудачный add не повреждает прежнюю статистику.
        const auto n = static_cast<long double>(count_+1);
        const auto delta = x-mean_;
        const auto m = mean_+delta/n;
        const auto m2 = m2_+delta*(x-m);
        if (!finite(m) || !finite(m2) || m2 < 0) return detail::overflow();
        ++count_; mean_=m; m2_=m2; min_=std::min(min_,x); max_=std::max(max_,x);
        return {};
    }
    Result<void> Moments::merge(const Moments& b) noexcept
    {
        if (b.count_ > max_samples-count_) return detail::overflow();
        if (b.count_ == 0) return {};
        if (count_ == 0) { *this=b; return {}; }
        const auto total=count_+b.count_;
        const auto delta=b.mean_-mean_;
        const auto ratio=static_cast<long double>(b.count_)/static_cast<long double>(total);
        const auto m=mean_+delta*ratio;
        const auto weight=static_cast<long double>(count_)*ratio;
        const auto m2=m2_+b.m2_+delta*(delta*weight);
        if (!finite(m) || !finite(m2) || m2 < 0) return detail::overflow();
        // Все чтения b до изменения полей: merge(*this) допустим.
        const auto low=std::min(min_,b.min_), high=std::max(max_,b.max_);
        count_=total; mean_=m; m2_=m2; min_=low; max_=high;
        return {};
    }
    std::optional<long double> Moments::mean() const noexcept { if (count_==0) return {}; return mean_; }
    std::optional<long double> Moments::minimum() const noexcept { if (count_==0) return {}; return min_; }
    std::optional<long double> Moments::maximum() const noexcept { if (count_==0) return {}; return max_; }
    Result<long double> Moments::variance(Variance kind) const noexcept
    {
        auto d=denominator(count_,kind); if (!d) return std::unexpected(d.error()); return checked_real(m2_/ *d);
    }
    Result<long double> Moments::stddev(Variance kind) const noexcept
    {
        auto v=variance(kind); if (!v) return v; return checked_real(std::sqrt(*v));
    }
    Result<void> Covariance::add(long double x,long double y) noexcept
    {
        if (!finite(x) || !finite(y)) return invalid();
        if (count_>=max_samples) return detail::overflow();
        if (count_==0) { count_=1; x_=x; y_=y; return {}; }
        const auto n=static_cast<long double>(count_+1);
        const auto dx=x-x_, dy=y-y_;
        const auto mx=x_+dx/n, my=y_+dy/n;
        const auto xx=xx_+dx*(x-mx), yy=yy_+dy*(y-my), xy=xy_+dx*(y-my);
        if (!finite(mx) || !finite(my) || !finite(xx) || !finite(yy) || !finite(xy) || xx<0 || yy<0)
            return detail::overflow();
        ++count_; x_=mx; y_=my; xx_=xx; yy_=yy; xy_=xy;
        return {};
    }
    Result<void> Covariance::merge(const Covariance& b) noexcept
    {
        if (b.count_>max_samples-count_) return detail::overflow();
        if (b.count_==0) return {};
        if (count_==0) { *this=b; return {}; }
        const auto total=count_+b.count_;
        const auto dx=b.x_-x_, dy=b.y_-y_;
        const auto ratio=static_cast<long double>(b.count_)/static_cast<long double>(total);
        const auto w=static_cast<long double>(count_)*ratio;
        const auto mx=x_+dx*ratio, my=y_+dy*ratio;
        const auto xx=xx_+b.xx_+dx*(dx*w), yy=yy_+b.yy_+dy*(dy*w), xy=xy_+b.xy_+dx*(dy*w);
        if (!finite(mx) || !finite(my) || !finite(xx) || !finite(yy) || !finite(xy) || xx<0 || yy<0)
            return detail::overflow();
        count_=total; x_=mx; y_=my; xx_=xx; yy_=yy; xy_=xy;
        return {};
    }
    Result<long double> Covariance::covariance(Variance kind) const noexcept
    {
        auto d=denominator(count_,kind); if (!d) return std::unexpected(d.error()); return checked_real(xy_/ *d);
    }
    Result<long double> Covariance::correlation() const noexcept
    {
        if (count_<2 || xx_<=0 || yy_<=0) return detail::domain();
        // Не умножаем xx*yy: оно может переполниться при конечной rho.
        const auto r=(xy_/std::sqrt(xx_))/std::sqrt(yy_);
        if (!finite(r)) return detail::overflow();
        // Небольшой выход за [-1,1] возможен вследствие округления.
        // Существенную численную ошибку не маскируем.
        constexpr auto tolerance=128*std::numeric_limits<long double>::epsilon();
        if (r < -1-tolerance || r > 1+tolerance) return detail::overflow();
        return std::clamp(r,-1.0L,1.0L);
    }
    Result<long double> Covariance::slope() const noexcept
    {
        if (count_<2 || xx_<=0) return detail::domain();
        return checked_real(xy_/xx_);
    }
    Result<long double> Covariance::intercept() const noexcept
    {
        auto b=slope(); if (!b) return b; return checked_real(std::fma(-*b,x_,y_));
    }
    Result<Ema> Ema::create(long double alpha) noexcept
    {
        if (!finite(alpha) || alpha<=0 || alpha>1) return invalid();
        return Ema(alpha);
    }
    Result<Ema> Ema::from_period(std::uint32_t period) noexcept
    {
        if (period==0) return invalid();
        return create(2.0L/(static_cast<long double>(period)+1));
    }
    Result<long double> Ema::add(long double x) noexcept
    {
        if (!finite(x)) return invalid();
        const auto v=value_ ? std::lerp(*value_,x,alpha_) : x;
        if (!finite(v)) return detail::overflow();
        value_=v; return v;
    }
    Result<RollingMoments> RollingMoments::create(std::size_t capacity)
    {
        if (capacity==0 || capacity>max_window) return invalid();
        try { return RollingMoments(capacity); }
        catch (const std::bad_alloc&) { return std::unexpected(std::make_error_code(std::errc::not_enough_memory)); }
    }
    RollingMoments::RollingMoments(RollingMoments&& b) noexcept
        : samples_(std::move(b.samples_)), next_(std::exchange(b.next_,0)), size_(std::exchange(b.size_,0))
    { b.samples_.clear(); }
    RollingMoments& RollingMoments::operator=(RollingMoments&& b) noexcept
    {
        if (this!=&b) { samples_=std::move(b.samples_); next_=std::exchange(b.next_,0); size_=std::exchange(b.size_,0); b.samples_.clear(); }
        return *this;
    }
    Result<void> RollingMoments::add(long double x) noexcept
    {
        if (samples_.empty() || !finite(x)) return invalid();
        samples_[next_]=x;
        next_=(next_+1)%samples_.size();
        if (size_<samples_.size()) ++size_;
        return {};
    }
    Result<Moments> RollingMoments::snapshot() const noexcept
    {
        if (samples_.empty()) return invalid();
        Moments m;
        auto i=size_==samples_.size()?next_:0;
        for (std::size_t n=0;n<size_;++n)
        {
            auto r=m.add(samples_[i]); if (!r) return std::unexpected(r.error());
            i=(i+1)%samples_.size();
        }
        return m;
    }
}
