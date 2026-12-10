#include <qxs/health.hpp>
int main()
{
    auto registry = qxs::health::Registry::create();
    if (!registry || !(*registry)->set_phase(qxs::health::Phase::running)) return 1;
    auto status = (*registry)->snapshot();
    return status && status->ready && status->live ? 0 : 2;
}
