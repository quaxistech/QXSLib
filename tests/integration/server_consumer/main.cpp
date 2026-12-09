#include <qxs/server/server.hpp>
#include <boost/asio/io_context.hpp>

#include <iostream>

int main()
{
    // Внешний потребитель знает только публичный заголовок и Asio.
    // Default options должны быть валидными; port 0 выбирает реальный порт.
    boost::asio::io_context io;
    auto server = qxs::server::Server::listen(io.get_executor(), {}, {});
    if (!server)
    {
        std::cerr << server.error().message() << '\n';
        return 1;
    }
    if ((*server)->port() == 0) return 2;
    if (!(*server)->request_stop()) return 3;
    io.run(); // Даже stop до первого run() должен корректно закрыть listener.
    if (!(*server)->statistics().stopped || (*server)->statistics().active != 0) return 4;
    return 0;
}
