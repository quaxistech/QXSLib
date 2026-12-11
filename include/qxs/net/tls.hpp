#pragma once

#include <qxs/net/url.hpp>

#include <boost/asio/ssl/context.hpp>

#include <openssl/ssl.h>

#include <memory>
#include <optional>
#include <string>

namespace qxs::net
{
    struct TlsIdentity
    {
        // Точный HTTPS/WSS origin, target только "/". Сертификат нельзя
        // отправить другому host/port/scheme или при redirect.
        std::string origin;
        std::string certificate_chain_file;
        std::string private_key_file;
    };
    struct TlsClientOptions
    {
        // Использовать системное хранилище
        // доверенных корневых сертификатов.
        bool system_roots = true;

        // Дополнительный либо единственный PEM bundle.
        //
        // Путь должен происходить из доверенной
        // конфигурации приложения.
        //
        // Не из URL, ответа удалённого сервера
        // или других недоверенных данных.
        std::string ca_file;
        std::optional<TlsIdentity> identity{};
    };

    // Проверяется перед DNS, в том числе для запросов без авторизации.
    [[nodiscard]] Result<void> check_tls_origin(const TlsClientOptions&, const Url&);
    // Копируем заранее загруженную identity из immutable SSL_CTX в новый
    // контекст libcurl. SSL_CTX и private key не экспортируются вызывающему API.
    [[nodiscard]] Result<void> copy_tls_identity(SSL_CTX* destination, SSL_CTX* source) noexcept;

    // ========================================================
    // Создание безопасного TLS client context.
    //
    // Один контекст можно использовать для нескольких
    // независимых SSL streams.
    //
    // После публикации контекста запрещено изменять
    // его параметры параллельно с использованием.
    //
    // unique_ptr обеспечивает единственного владельца.
    //
    // TLS context должен оставаться доступным согласно
    // контракту использующего его приложения.
    // ========================================================

    [[nodiscard]]
    Result<
        std::unique_ptr<boost::asio::ssl::context>
    > create_client_tls_context(
        const TlsClientOptions& options = {}
    );

    // ========================================================
    // Настройка TLS identity конкретного соединения.
    //
    // Применяется к свежему client SSL до handshake.
    //
    // Ровно один раз для данного соединения.
    //
    // При любой ошибке объект SSL необходимо уничтожить,
    // а не использовать его в частично настроенном состоянии.
    //
    // SNI и проверка сертификата используют URL host,
    // а не IP, полученный в результате DNS.
    // ========================================================

    [[nodiscard]]
    Result<void> configure_client_tls(
        SSL* ssl,
        const Url& url
    );

    // Дополнительная проверка после УСПЕШНОГО handshake.
    //
    // Не заменяет configure_client_tls().
    //
    // Не должна использоваться отдельно от предварительной
    // настройки ожидаемой TLS identity.
    [[nodiscard]]
    Result<void> check_tls_peer(
        const SSL* ssl
    ) noexcept;
}
