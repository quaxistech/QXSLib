#pragma once

#include <qxs/net/url.hpp>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace qxs::net
{
    // Не URL из запроса, а неизменяемая конфигурация конкретного клиента.
    // Серверная identity проверяется ядром Linux до отправки HTTP/upgrade.
    struct UnixEndpoint
    {
        std::string path;
        std::uint32_t server_uid;
        std::optional<std::uint32_t> server_gid;
    };
    struct UnixPeer
    {
        std::uint32_t uid, gid, pid;
    };
    // Только абсолютные pathname sockets; без '.', '..', пустых компонентов,
    // NUL, abstract namespace и переполнения sockaddr_un.sun_path.
    [[nodiscard]] bool valid_unix_path(std::string_view) noexcept;
    [[nodiscard]] Result<UnixPeer> unix_peer(int socket) noexcept;
    [[nodiscard]] Result<void> check_unix_peer(int socket, const UnixEndpoint&) noexcept;
    // Локальный транспорт не использует DNS/EndpointPolicy. URL задаёт
    // только Host и target: http://localhost/... либо ws://localhost/....
    [[nodiscard]] Result<void> check_unix_url(const Url&, Scheme expected) noexcept;
}
