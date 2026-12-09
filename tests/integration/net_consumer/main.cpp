#include <qxs/net/control.hpp>
#include <qxs/net/endpoint.hpp>
#include <qxs/net/resolver.hpp>
#include <qxs/net/tls.hpp>
#include <qxs/net/url.hpp>

#include <boost/asio/io_context.hpp>

#include <chrono>
#include <cstdlib>

int main()
{
    using namespace std::chrono_literals;

    namespace net = qxs::net;

    auto url = net::parse_url(
        "https://8.8.8.8/"
    );

    if (!url)
    {
        return EXIT_FAILURE;
    }

    boost::asio::io_context io;

    auto resolver = net::DnsResolver::create(
        io.get_executor()
    );

    auto deadline =
        net::Deadline::after(5s);

    if (!resolver || !deadline)
    {
        return EXIT_FAILURE;
    }

    bool completed = false;

    bool valid = false;

    const auto admission = resolver->async_resolve(
        *url,

        net::EndpointPolicy::public_only(),

        *deadline,

        {},

        [&](auto result)
        {
            completed = true;

            valid =
                result.has_value() &&
                result->addresses().size() == 1 &&
                result->addresses()[0].port() == 443;
        }
    );

    if (!admission)
    {
        return EXIT_FAILURE;
    }

    // Выполняется только проверка IP literal.
    // Реальное сетевое соединение не открывается.
    io.run();

    if (!completed ||
        !valid ||
        resolver->inflight() != 0)
    {
        return EXIT_FAILURE;
    }

    // Проверяем также транзитивную линковку OpenSSL.
    auto tls =
        net::create_client_tls_context();

    if (!tls)
    {
        return EXIT_FAILURE;
    }

    auto limiter =
        net::RateLimiter::create();

    if (!limiter)
    {
        return EXIT_FAILURE;
    }

    const auto decision =
        (*limiter)->try_acquire();

    if (!decision || !decision->allowed)
    {
        return EXIT_FAILURE;
    }

    return EXIT_SUCCESS;
}
