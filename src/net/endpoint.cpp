#include <qxs/net/endpoint.hpp>
#include <qxs/net/error.hpp>

#include <algorithm>
#include <array>
#include <utility>

namespace qxs::net
{
    namespace
    {
        using boost::asio::ip::address;

        // ====================================================
        // Базовая проверка unicast.
        //
        // Даже явно доверенный origin не должен использовать
        // адреса, которые не представляют допустимый unicast
        // peer нашего сетевого профиля.
        //
        // IPv6 scoped addresses требуют дополнительной
        // семантики выбора интерфейса и здесь запрещены.
        //
        // IPv4-mapped IPv6 запрещаем, чтобы исключить
        // обход IPv4-политики через другую форму адреса.
        // ====================================================

        bool usable_unicast(
            const address& ip
        ) noexcept
        {
            if (ip.is_v4())
            {
                const auto bytes =
                    ip.to_v4().to_bytes();

                return
                    bytes[0] != 0 &&
                    bytes[0] < 224;
            }

            const auto v6 = ip.to_v6();

            return
                v6.scope_id() == 0 &&
                !v6.is_unspecified() &&
                !v6.is_multicast() &&
                !v6.is_v4_mapped() &&
                !v6.is_link_local();
        }

        // ====================================================
        // IPv4 prefix.
        //
        // network содержит сетевую часть адреса,
        // bits — длину сетевого префикса.
        // ====================================================

        struct Prefix4
        {
            std::uint32_t network;

            unsigned bits;
        };

        // Значения в сетевом порядке битов.
        //
        // to_uint() возвращает число с первым октетом
        // в старших восьми битах независимо от endian CPU.
        //
        // Источник специальных диапазонов:
        // IANA IPv4 Special-Purpose Address Registry.
        //
        // Некоторые специальные глобально доступные
        // диапазоны также запрещены намеренно.
        constexpr std::array blocked_v4
        {
            Prefix4{0x00000000U, 8},   // 0.0.0.0/8

            Prefix4{0x0A000000U, 8},   // 10.0.0.0/8

            Prefix4{0x64400000U, 10},  // 100.64.0.0/10

            Prefix4{0x7F000000U, 8},   // 127.0.0.0/8

            Prefix4{0xA9FE0000U, 16},  // 169.254.0.0/16

            Prefix4{0xAC100000U, 12},  // 172.16.0.0/12

            Prefix4{0xC0000000U, 24},  // 192.0.0.0/24

            Prefix4{0xC0000200U, 24},  // 192.0.2.0/24

            Prefix4{0xC01FC400U, 24},  // 192.31.196.0/24

            Prefix4{0xC034C100U, 24},  // 192.52.193.0/24

            Prefix4{0xC0586300U, 24},  // 192.88.99.0/24

            Prefix4{0xC0A80000U, 16},  // 192.168.0.0/16

            Prefix4{0xC0AF3000U, 24},  // 192.175.48.0/24

            Prefix4{0xC6120000U, 15},  // 198.18.0.0/15

            Prefix4{0xC6336400U, 24},  // 198.51.100.0/24

            Prefix4{0xCB007100U, 24},  // 203.0.113.0/24

            Prefix4{0xE0000000U, 4},   // 224.0.0.0/4

            Prefix4{0xF0000000U, 4}    // 240.0.0.0/4
        };

        // ====================================================
        // Дополнительная проверка публичного DNS-имени.
        //
        // URL parser уже проверил синтаксис меток.
        //
        // Здесь запрещаем single-label names и специальные
        // доменные пространства для публичного режима.
        // ====================================================

        bool public_dns_name(
            std::string_view host
        ) noexcept
        {
            if (host.find('.') == std::string_view::npos)
            {
                return false;
            }

            constexpr std::array<std::string_view, 8> blocked
            {
                "localhost",
                "local",
                "internal",
                "invalid",
                "test",
                "example",
                "onion",
                "arpa"
            };

            for (const auto suffix : blocked)
            {
                // Проверяем границу DNS-метки.
                //
                // Например:
                //
                // service.local — запрещено;
                // service.notlocal — не совпадает с .local.
                if (host == suffix ||
                    (host.size() > suffix.size() &&
                     host.ends_with(suffix) &&
                     host[host.size() - suffix.size() - 1]
                        == '.'))
                {
                    return false;
                }
            }

            return true;
        }
    }

    bool is_public_address(
        const boost::asio::ip::address& ip
    ) noexcept
    {
        if (!usable_unicast(ip))
        {
            return false;
        }

        if (ip.is_v4())
        {
            const auto number =
                ip.to_v4().to_uint();

            for (const auto prefix : blocked_v4)
            {
                // Сдвиг удаляет host bits.
                //
                // Если сетевые части совпали,
                // IP входит в запрещённый CIDR.
                if (
                    (number >> (32U - prefix.bits)) ==
                    (prefix.network >> (32U - prefix.bits))
                )
                {
                    return false;
                }
            }

            return true;
        }

        // ====================================================
        // IPv6.
        //
        // Разрешаем только global-unicast 2000::/3
        // и исключаем специальные префиксы внутри него.
        //
        // Остальные диапазоны, включая NAT64 well-known,
        // ULA и IPv4-mapped, отклоняются.
        // ====================================================

        const auto b =
            ip.to_v6().to_bytes();

        if ((b[0] & 0xE0U) != 0x20U)
        {
            return false;
        }

        // 2001::/23 — специальные назначения IETF,
        // включая Teredo.
        if (b[0] == 0x20U &&
            b[1] == 0x01U &&
            b[2] <= 0x01U)
        {
            return false;
        }

        // 2001:db8::/32 — documentation.
        if (b[0] == 0x20U &&
            b[1] == 0x01U &&
            b[2] == 0x0DU &&
            b[3] == 0xB8U)
        {
            return false;
        }

        // 2002::/16 — 6to4.
        if (b[0] == 0x20U &&
            b[1] == 0x02U)
        {
            return false;
        }

        // 3fff::/20 — documentation.
        if (b[0] == 0x3FU &&
            b[1] == 0xFFU &&
            (b[2] & 0xF0U) == 0)
        {
            return false;
        }

        // 2620:4f:8000::/48 — AS112.
        if (b[0] == 0x26U &&
            b[1] == 0x20U &&
            b[2] == 0 &&
            b[3] == 0x4FU &&
            b[4] == 0x80U &&
            b[5] == 0)
        {
            return false;
        }

        return true;
    }

    EndpointPolicy EndpointPolicy::public_only(
        bool allow_plaintext
    )
    {
        EndpointPolicy policy;

        policy.allow_plaintext_ = allow_plaintext;

        return policy;
    }

    Result<EndpointPolicy> EndpointPolicy::trusted_origin(
        const Url& origin,
        std::span<const boost::asio::ip::address>
            allowed_nonpublic
    )
    {
        if (allowed_nonpublic.size() >
            max_resolved_endpoints)
        {
            return std::unexpected(
                make_error_code(Errc::too_many_endpoints)
            );
        }

        EndpointPolicy policy;

        policy.origin_ = Origin
        {
            origin.scheme(),
            origin.host(),
            origin.port()
        };

        // Незашифрованный транспорт разрешается только
        // тогда, когда доверенная конфигурация
        // прямо содержит HTTP или WS origin.
        policy.allow_plaintext_ = !origin.secure();

        policy.allowed_nonpublic_.reserve(
            allowed_nonpublic.size()
        );

        for (const auto& address : allowed_nonpublic)
        {
            if (!usable_unicast(address) ||
                is_public_address(address))
            {
                return std::unexpected(
                    make_error_code(Errc::address_denied)
                );
            }

            // Удаляем дубликаты разрешённых адресов.
            if (std::ranges::find(
                    policy.allowed_nonpublic_,
                    address
                ) == policy.allowed_nonpublic_.end())
            {
                policy.allowed_nonpublic_.push_back(address);
            }
        }

        // Проверяем исходную конфигурацию сразу.
        //
        // Например, приватный IP literal без соответствующего
        // allowlist будет отклонён уже при создании политики.
        if (auto checked = policy.check_url(origin);
            !checked)
        {
            return std::unexpected(checked.error());
        }

        return policy;
    }

    Result<void> EndpointPolicy::check_address(
        const boost::asio::ip::address& ip
    ) const
    {
        if (!usable_unicast(ip) ||
            (!is_public_address(ip) &&
             std::ranges::find(
                allowed_nonpublic_,
                ip
             ) == allowed_nonpublic_.end()))
        {
            return std::unexpected(
                make_error_code(Errc::address_denied)
            );
        }

        return {};
    }

    Result<void> EndpointPolicy::check_url(
        const Url& url
    ) const
    {
        if (url.host().empty() ||
            (!url.secure() && !allow_plaintext_))
        {
            return std::unexpected(
                make_error_code(Errc::origin_denied)
            );
        }

        if (origin_)
        {
            // Только точный origin.
            //
            // Никаких substring, wildcard,
            // неявного разрешения поддоменов или смены порта.
            if (origin_->scheme != url.scheme() ||
                origin_->host != url.host() ||
                origin_->port != url.port())
            {
                return std::unexpected(
                    make_error_code(Errc::origin_denied)
                );
            }
        }
        else if (
            url.port() != default_port(url.scheme()) ||
            (!url.literal() &&
             !public_dns_name(url.host())))
        {
            return std::unexpected(
                make_error_code(Errc::origin_denied)
            );
        }

        // Для IP literal проверка выполняется немедленно,
        // без обращения к DNS.
        if (url.literal())
        {
            return check_address(*url.literal());
        }

        return {};
    }

    ResolvedEndpoint::ResolvedEndpoint(
        const Url& url,
        std::vector<TcpEndpoint> addresses
    )
        : url_(url),
          addresses_(std::move(addresses))
    {
    }

    bool ResolvedEndpoint::allows_peer(
        const TcpEndpoint& peer
    ) const noexcept
    {
        // operator== для tcp::endpoint сравнивает
        // адрес и порт.
        return
            std::ranges::find(addresses_, peer) !=
            addresses_.end();
    }

    Result<ResolvedEndpoint> approve_endpoints(
        const Url& url,
        const EndpointPolicy& policy,
        std::span<const TcpEndpoint> candidates
    )
    {
        if (auto checked = policy.check_url(url);
            !checked)
        {
            return std::unexpected(checked.error());
        }

        if (candidates.empty())
        {
            return std::unexpected(
                make_error_code(Errc::invalid_resolution)
            );
        }

        if (candidates.size() > max_resolved_endpoints)
        {
            return std::unexpected(
                make_error_code(Errc::too_many_endpoints)
            );
        }

        std::vector<TcpEndpoint> accepted;

        accepted.reserve(candidates.size());

        for (const auto& peer : candidates)
        {
            // Проверяем соответствие порта.
            //
            // Для IP literal дополнительно запрещаем
            // подмену исходного IP другим адресом.
            if (peer.port() != url.port() ||
                (url.literal() &&
                 peer.address() != *url.literal()))
            {
                return std::unexpected(
                    make_error_code(Errc::invalid_resolution)
                );
            }

            if (auto checked =
                    policy.check_address(peer.address());
                !checked)
            {
                // Не возвращаем частично проверенный список.
                // Один запрещённый IP отклоняет весь результат.
                return std::unexpected(checked.error());
            }

            // Сохраняем порядок resolver,
            // одновременно удаляя дубликаты.
            if (std::ranges::find(accepted, peer) ==
                accepted.end())
            {
                accepted.push_back(peer);
            }
        }

        return ResolvedEndpoint(
            url,
            std::move(accepted)
        );
    }
}
