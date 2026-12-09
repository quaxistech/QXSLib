#pragma once

#include <qxs/net/url.hpp>

#include <boost/asio/ip/tcp.hpp>

#include <span>
#include <vector>

namespace qxs::net
{
    // Используем готовый тип Boost.Asio,
    // содержащий одновременно IP-адрес и порт.
    using TcpEndpoint =
        boost::asio::ip::tcp::endpoint;

    inline constexpr std::size_t max_resolved_endpoints = 64;

    // Консервативная классификация IP.
    //
    // Не является проверкой системной таблицы маршрутизации
    // или гарантией доступности адреса из Интернета.
    [[nodiscard]]
    bool is_public_address(
        const boost::asio::ip::address& address
    ) noexcept;

    // ========================================================
    // Политика сетевого назначения.
    //
    // public_only:
    //
    // - HTTPS/WSS по умолчанию;
    // - стандартный порт;
    // - публичные IP.
    //
    // trusted_origin:
    //
    // - точное совпадение scheme, host и port;
    // - публичные IP;
    // - дополнительные явно разрешённые непубличные IP.
    //
    // Доверенная политика должна создаваться из конфигурации
    // приложения, а не из произвольного входящего URL.
    // ========================================================

    class EndpointPolicy final
    {
    public:

        [[nodiscard]]
        static EndpointPolicy public_only(
            bool allow_plaintext = false
        );

        [[nodiscard]]
        static Result<EndpointPolicy> trusted_origin(
            const Url& origin,
            std::span<const boost::asio::ip::address>
                allowed_nonpublic = {}
        );

        [[nodiscard]]
        Result<void> check_url(
            const Url& url
        ) const;

        [[nodiscard]]
        Result<void> check_address(
            const boost::asio::ip::address& address
        ) const;

    private:

        EndpointPolicy() = default;

        bool allow_plaintext_ = false;

        // Не храним произвольные CIDR или wildcard-разрешения.
        // Для локальных endpoints перечисляем конкретные IP.
        std::vector<boost::asio::ip::address>
            allowed_nonpublic_;

        struct Origin
        {
            Scheme scheme;

            std::string host;

            std::uint16_t port;
        };

        // Сохраняем только origin.
        //
        // Path и query исходного URL политике не нужны.
        // Это также исключает ненужное копирование
        // потенциально чувствительных параметров.
        std::optional<Origin> origin_;
    };

    // ========================================================
    // Проверенное сетевое назначение.
    //
    // Связывает исходное имя для HTTP/TLS
    // с проверенными IP:port.
    //
    // Потребитель обязан:
    //
    // - подключаться к одному из этих endpoints;
    // - не разрешать имя повторно перед подключением;
    // - проверять фактический remote_endpoint;
    // - сохранять исходное имя для HTTP Host и TLS.
    // ========================================================

    class ResolvedEndpoint final
    {
    public:

        [[nodiscard]]
        const Url& url() const noexcept
        {
            return url_;
        }

        [[nodiscard]]
        const std::vector<TcpEndpoint>&
        addresses() const noexcept
        {
            return addresses_;
        }

        [[nodiscard]]
        bool allows_peer(
            const TcpEndpoint& peer
        ) const noexcept;

    private:

        friend Result<ResolvedEndpoint> approve_endpoints(
            const Url&,
            const EndpointPolicy&,
            std::span<const TcpEndpoint>
        );

        ResolvedEndpoint(
            const Url& url,
            std::vector<TcpEndpoint> addresses
        );

        Url url_;

        std::vector<TcpEndpoint> addresses_;
    };

    // Используется DNS resolver и другими доверенными
    // источниками результатов разрешения адресов.
    //
    // Если хотя бы один адрес запрещён,
    // отклоняется весь результат.
    //
    // Порядок допустимых уникальных адресов сохраняется.
    [[nodiscard]]
    Result<ResolvedEndpoint> approve_endpoints(
        const Url& url,
        const EndpointPolicy& policy,
        std::span<const TcpEndpoint> candidates
    );
}
