#include <qxs/metrics.hpp>
int main()
{
    auto registry = qxs::metrics::Registry::create();
    if (!registry) return 1;
    auto metric = (*registry)->add({"example_total", "Example", qxs::metrics::Kind::counter, {}, {}});
    if (!metric || !metric->increment()) return 2;
    auto text = (*registry)->prometheus();
    return text && text->find("example_total 1\n") != std::string::npos ? 0 : 3;
}
