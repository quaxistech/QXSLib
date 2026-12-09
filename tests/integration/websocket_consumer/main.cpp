#include <qxs/websocket/client.hpp>
#include <boost/asio/io_context.hpp>
#include <iostream>

int main()
{
    // Приложение владеет io_context; библиотека не создаёт свои потоки.
    // Внешний потребитель не подключает вручную OpenSSL, Boost или Threads.
    boost::asio::io_context io;
    auto client = qxs::websocket::Client::create(io.get_executor());
    if (!client)
    {
        std::cerr << client.error().message() << '\n';
        return 1;
    }
    (*client)->shutdown();
    auto result = (*client)->connect({"wss://example.com/", qxs::net::EndpointPolicy::public_only(), {}, {}},
        {[](qxs::websocket::Event) {}, [](std::uint64_t, qxs::websocket::Message) {}});
    // Проверяем admission после shutdown без фактического внешнего I/O.
    if (result || result.error() != std::errc::operation_canceled) return 2;
    client->reset();
    io.run();
    return 0;
}
