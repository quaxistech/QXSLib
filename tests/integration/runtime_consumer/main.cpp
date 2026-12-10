#include <qxs/runtime.hpp>
int main()
{
    auto runtime = qxs::runtime::Runtime::create();
    if (!runtime || !(*runtime)->start()) return 1;
    auto ticket = (*runtime)->pool().submit([](qxs::ops::Control) -> qxs::Result<void>{ return {}; });
    if (!ticket || !(*runtime)->shutdown()) return 2;
    return ticket->future().get().started && !ticket->future().get().error ? 0 : 3;
}
