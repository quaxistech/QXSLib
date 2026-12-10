#include <qxs/process.hpp>
int main()
{
    qxs::process::Request request;
    request.executable = "/usr/bin/true";
    auto result = qxs::process::run(request);
    return result && result->success() ? 0 : 1;
}
