#include <qxs/http/client.hpp>

#include <chrono>
#include <iostream>

int main()
{
    using namespace std::chrono_literals;
    auto client = qxs::http::Client::create();
    if (!client)
    {
        std::cerr << client.error().message() << '\n';
        return 1;
    }

    auto deadline = qxs::net::Deadline::after(1s);
    if (!deadline) return 2;

    // Не обращаемся к внешней сети. Публичная policy должна отклонить
    // loopback/нестандартный port ещё на admission, без вызова handler.
    bool callback_called = false;
    auto admitted = (*client)->async_request(
        qxs::http::Request("http://127.0.0.1:12345/", *deadline),
        [&callback_called](qxs::http::Outcome) { callback_called = true; });
    if (!(*client)->shutdown()) return 3;
    if (admitted || callback_called) return 4;
    const auto stats = (*client)->statistics();
    if (stats.accepted != 0 || stats.rejected != 1 || stats.completed != 0) return 5;
    return 0;
}
