#include "transport_impl.hpp"

namespace qxs::websocket::detail
{
    // Отдельная инстанциация Beast для Linux Unix transport.
    std::unique_ptr<Transport> make_local(boost::asio::any_io_executor executor, std::size_t limit)
    { return std::make_unique<Stream<false, true>>(std::move(executor), limit); }
}
