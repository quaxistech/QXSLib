#include "transport_impl.hpp"

namespace qxs::websocket::detail
{
    std::unique_ptr<Transport> make_plain(boost::asio::any_io_executor executor, std::size_t limit)
    {
        // Отдельная единица трансляции уменьшает пиковую память компилятора:
        // здесь инстанцируется только plaintext-вариант Beast.
        return std::make_unique<Stream<false>>(std::move(executor), limit);
    }
}
