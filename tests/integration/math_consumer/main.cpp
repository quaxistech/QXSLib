#include <qxs/math.hpp>
int main()
{
    // Ни Boost, ни Decimal, ни OpenSSL не требуются.
    qxs::math::Moments m;
    if (!m.add(1) || !m.add(3)) return 1;
    auto v=m.variance(qxs::math::Variance::population);
    auto n=qxs::math::checked_add(2,3);
    return v && *v==1 && n && *n==5 ? 0 : 1;
}
