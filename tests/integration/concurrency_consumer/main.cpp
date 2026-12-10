#include <qxs/concurrency.hpp>
int main()
{
    auto pool = qxs::concurrency::Pool::create({1, 2});
    if (!pool) return 1;
    auto ticket = (*pool)->submit([](qxs::ops::Control) -> qxs::Result<void>{ return {}; });
    if (!ticket) return 2;
    (*pool)->join();
    return ticket->future().get().started && !ticket->future().get().error ? 0 : 3;
}
