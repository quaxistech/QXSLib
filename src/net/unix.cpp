#include <qxs/net/unix.hpp>
#include <qxs/net/error.hpp>
#include <sys/socket.h>
#include <sys/un.h>
#include <cerrno>
#include <limits>

namespace qxs::net
{
    bool valid_unix_path(std::string_view path) noexcept
    {
        if (path.size() < 2 || path.size() >= sizeof(sockaddr_un::sun_path) ||
            path.front() != '/' || path.back() == '/' || path.find('\0') != path.npos)
            return false;
        path.remove_prefix(1);
        while (!path.empty())
        {
            const auto slash = path.find('/');
            const auto component = path.substr(0, slash);
            if (component.empty() || component == "." || component == "..") return false;
            if (slash == path.npos) break;
            path.remove_prefix(slash + 1);
        }
        return true;
    }
    Result<UnixPeer> unix_peer(int socket) noexcept
    {
        sockaddr_un address{};
        socklen_t address_size = sizeof(address);
        if (::getpeername(socket, reinterpret_cast<sockaddr*>(&address), &address_size) != 0)
            return std::unexpected(std::error_code(errno, std::generic_category()));
        if (address.sun_family != AF_UNIX)
            return std::unexpected(make_error_code(Errc::address_denied));
        struct ucred peer{};
        socklen_t size = sizeof(peer);
        if (::getsockopt(socket, SOL_SOCKET, SO_PEERCRED, &peer, &size) != 0)
            return std::unexpected(std::error_code(errno, std::generic_category()));
        if (size != sizeof(peer) || peer.pid <= 0 ||
            peer.uid == std::numeric_limits<uid_t>::max() || peer.gid == std::numeric_limits<gid_t>::max())
            return std::unexpected(make_error_code(Errc::address_denied));
        return UnixPeer{static_cast<std::uint32_t>(peer.uid), static_cast<std::uint32_t>(peer.gid),
                        static_cast<std::uint32_t>(peer.pid)};
    }
    Result<void> check_unix_peer(int socket, const UnixEndpoint& endpoint) noexcept
    {
        auto peer = unix_peer(socket);
        if (!peer) return std::unexpected(peer.error());
        if (peer->uid != endpoint.server_uid || (endpoint.server_gid && peer->gid != *endpoint.server_gid))
            return std::unexpected(make_error_code(Errc::address_denied));
        return {};
    }
    Result<void> check_unix_url(const Url& url, Scheme expected) noexcept
    {
        if ((expected != Scheme::http && expected != Scheme::ws) || url.scheme() != expected ||
            url.host() != "localhost" || url.port() != default_port(expected) || url.literal())
            return std::unexpected(make_error_code(Errc::origin_denied));
        return {};
    }
}
