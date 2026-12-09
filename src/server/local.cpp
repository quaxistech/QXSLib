#include "session.hpp"
namespace qxs::server::detail
{
    // Unix domain socket использует тот же HTTP и WS state machine,
    // но admission/identity обеспечивает Linux SO_PEERCRED вместо IP.
    std::shared_ptr<Session> make_local(std::shared_ptr<State> state, Peer peer, Local::socket socket)
    { return std::make_shared<SessionImpl<Local::socket>>(std::move(state), std::move(peer), std::move(socket)); }
}
