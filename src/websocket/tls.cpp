#include "transport_impl.hpp"

namespace qxs::websocket::detail
{
    std::unique_ptr<Transport> make_tls(boost::asio::any_io_executor executor,
        boost::asio::ssl::context& tls, std::size_t limit)
    {
        // SSL context принадлежит общему Context и живёт дольше stream.
        return std::make_unique<Stream<true>>(std::move(executor), tls, limit);
    }
}
