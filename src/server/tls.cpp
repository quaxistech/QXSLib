#include "session.hpp"
namespace qxs::server::detail
{
    std::shared_ptr<Session> make_tls(std::shared_ptr<State> state, Peer peer, Tcp::socket socket)
    {
        // SSL context принадлежит State, который удерживает каждая Session.
        // Не меняем параметры контекста после запуска listener.
        auto& context = *state->tls_context;
        return std::make_shared<SessionImpl<ssl::stream<Tcp::socket>>>(
            std::move(state), std::move(peer), std::move(socket), context);
    }
}
