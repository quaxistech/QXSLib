#include "session.hpp"
namespace qxs::server::detail
{
    // Отдельная единица трансляции ограничивает пиковую память компилятора
    // при инстанцировании тяжёлых шаблонов Beast и Asio coroutine.
    std::shared_ptr<Session> make_plain(std::shared_ptr<State> state, Peer peer, Tcp::socket socket)
    { return std::make_shared<SessionImpl<Tcp::socket>>(std::move(state), std::move(peer), std::move(socket)); }
}
