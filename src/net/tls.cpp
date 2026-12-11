#include <qxs/net/tls.hpp>
#include <qxs/net/error.hpp>
#include <qxs/secrets.hpp>
#include <openssl/pem.h>
#include <openssl/crypto.h>
#include <filesystem>

#include <boost/system/system_error.hpp>

#include <openssl/x509v3.h>

#include <new>

namespace qxs::net
{
    namespace
    {
        std::error_code setup_error() noexcept
        {
            return make_error_code(
                Errc::tls_setup_failed
            );
        }
    }

    namespace
    {
        bool identity_path(const std::string& path)
        { return !path.empty() && path.size() <= 4096 && path.find('\0') == path.npos && std::filesystem::path(path).is_absolute(); }
        Result<Url> identity_origin(const TlsIdentity& identity)
        {
            auto url = parse_url(identity.origin);
            if (!url || !url->secure() || url->target() != "/" ||
                !identity_path(identity.certificate_chain_file) || !identity_path(identity.private_key_file))
                return std::unexpected(std::make_error_code(std::errc::invalid_argument));
            return url;
        }
        Result<void> load_identity(SSL_CTX* context, const TlsIdentity& identity)
        {
            auto checked = identity_origin(identity);
            if (!checked) return std::unexpected(checked.error());
            // Секретный файл проверяется существующим модулем QXSLib.
            // Не читаем PEM через API, способный вызвать интерактивный prompt.
            auto key = qxs::read_secret_file(identity.private_key_file, 65536);
            if (!key) return std::unexpected(key.error());
            struct Cleanse { std::string& data; ~Cleanse() { OPENSSL_cleanse(data.data(), data.size()); } } cleanse{*key};
            if (key->empty()) return std::unexpected(setup_error());
            std::unique_ptr<BIO, decltype(&BIO_free)> bio(BIO_new_mem_buf(key->data(), static_cast<int>(key->size())), BIO_free);
            if (!bio) return std::unexpected(setup_error());
            std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> private_key(
                PEM_read_bio_PrivateKey(bio.get(), nullptr, [](char*, int, int, void*) -> int { return 0; }, nullptr), EVP_PKEY_free);
            if (!private_key || SSL_CTX_use_certificate_chain_file(context, identity.certificate_chain_file.c_str()) != 1 ||
                SSL_CTX_use_PrivateKey(context, private_key.get()) != 1 || SSL_CTX_check_private_key(context) != 1)
                return std::unexpected(setup_error());
            return {};
        }
    }
    Result<void> check_tls_origin(const TlsClientOptions& options, const Url& url)
    {
        if (!options.identity) return {};
        auto origin = identity_origin(*options.identity);
        if (!origin) return std::unexpected(origin.error());
        if (!url.secure() || !url.same_origin(*origin)) return std::unexpected(make_error_code(Errc::origin_denied));
        return {};
    }
    Result<void> copy_tls_identity(SSL_CTX* destination, SSL_CTX* source) noexcept
    {
        if (!destination || !source) return std::unexpected(setup_error());
        auto* cert = SSL_CTX_get0_certificate(source);
        auto* key = SSL_CTX_get0_privatekey(source);
        STACK_OF(X509)* chain = nullptr;
        if (!cert || !key || SSL_CTX_get0_chain_certs(source, &chain) != 1 ||
            SSL_CTX_use_certificate(destination, cert) != 1 || SSL_CTX_use_PrivateKey(destination, key) != 1 ||
            (chain && SSL_CTX_set1_chain(destination, chain) != 1) || SSL_CTX_check_private_key(destination) != 1)
            return std::unexpected(setup_error());
        return {};
    }

    // ========================================================
    // Создание client SSL context.
    // ========================================================

    Result<
        std::unique_ptr<boost::asio::ssl::context>
    > create_client_tls_context(
        const TlsClientOptions& options
    )
    {
        // Запрещаем конфигурацию без источника доверия.
        //
        // Нельзя silently отключать проверку сертификатов,
        // если системное хранилище недоступно.
        if (
            (!options.system_roots &&
             options.ca_file.empty()) ||
            options.ca_file.size() > 4096 ||
            options.ca_file.find('\0') != std::string::npos
        )
        {
            return std::unexpected(
                std::make_error_code(
                    std::errc::invalid_argument
                )
            );
        }

        try
        {
            auto context =
                std::make_unique<
                    boost::asio::ssl::context
                >(
                    boost::asio::ssl::context::tls_client
                );

            // native_handle() возвращает заимствованный
            // указатель на внутренний SSL_CTX.
            //
            // Не вызываем SSL_CTX_free(native):
            // владельцем является объект Boost.Asio.
            SSL_CTX* native =
                context->native_handle();

            // =============================================
            // Минимальная версия TLS.
            //
            // SSLv2, SSLv3, TLS 1.0 и TLS 1.1 запрещены.
            //
            // Максимальную версию не ограничиваем TLS 1.2:
            // TLS 1.3 должен оставаться доступным.
            // =============================================

            if (
                SSL_CTX_set_min_proto_version(
                    native,
                    TLS1_2_VERSION
                ) != 1
            )
            {
                return std::unexpected(
                    setup_error()
                );
            }

            // Отключаем TLS compression
            // и повторное renegotiation.
            //
            // Не создаём собственный список cipher suites.
            // Используем действующую политику OpenSSL.
            SSL_CTX_set_options(
                native,
                SSL_OP_NO_COMPRESSION |
                SSL_OP_NO_RENEGOTIATION
            );

            // Обязательная проверка цепочки сертификатов.
            //
            // nullptr означает стандартный механизм
            // проверки OpenSSL, без пользовательского
            // callback, который мог бы игнорировать ошибки.
            SSL_CTX_set_verify(
                native,
                SSL_VERIFY_PEER,
                nullptr
            );

            // =============================================
            // Системное хранилище CA.
            // =============================================

            if (
                options.system_roots &&
                SSL_CTX_set_default_verify_paths(
                    native
                ) != 1
            )
            {
                return std::unexpected(
                    setup_error()
                );
            }

            // =============================================
            // Дополнительный либо отдельный CA bundle.
            //
            // Если system_roots=false, используется
            // только явно заданный файл CA.
            // =============================================

            if (
                !options.ca_file.empty() &&
                SSL_CTX_load_verify_locations(
                    native,
                    options.ca_file.c_str(),
                    nullptr
                ) != 1
            )
            {
                return std::unexpected(
                    setup_error()
                );
            }

            if (options.identity)
                if (auto loaded = load_identity(native, *options.identity); !loaded)
                    return std::unexpected(loaded.error());
            // Не переносим авторизацию через TLS session cache или 0-RTT.
            SSL_CTX_set_session_cache_mode(native, SSL_SESS_CACHE_OFF);
            SSL_CTX_set_options(native, SSL_OP_NO_TICKET);
            return context;
        }
        catch (const std::bad_alloc&)
        {
            return std::unexpected(
                std::make_error_code(
                    std::errc::not_enough_memory
                )
            );
        }
        catch (const boost::system::system_error& e)
        {
            return std::unexpected(
                static_cast<std::error_code>(
                    e.code()
                )
            );
        }
        catch (const std::system_error& e)
        {
            return std::unexpected(
                e.code()
            );
        }
    }

    // ========================================================
    // TLS identity отдельного соединения.
    // ========================================================

    Result<void> configure_client_tls(
        SSL* ssl,
        const Url& url
    )
    {
        // Проверяем, что SSL:
        //
        // - существует;
        // - предназначен для защищённого URL;
        // - является клиентским;
        // - ещё не начал TLS handshake.
        if (
            !ssl ||
            !url.secure() ||
            url.host().empty() ||
            SSL_is_server(ssl) ||
            !SSL_in_before(ssl)
        )
        {
            return std::unexpected(
                std::make_error_code(
                    std::errc::invalid_argument
                )
            );
        }

        // Повторно устанавливаем необходимые требования
        // непосредственно на SSL connection.
        //
        // Это делает критический контракт явным
        // на уровне каждого соединения.
        if (
            SSL_set_min_proto_version(
                ssl,
                TLS1_2_VERSION
            ) != 1
        )
        {
            return std::unexpected(
                setup_error()
            );
        }

        SSL_set_options(
            ssl,
            SSL_OP_NO_COMPRESSION |
            SSL_OP_NO_RENEGOTIATION
        );

        SSL_set_verify(
            ssl,
            SSL_VERIFY_PEER,
            nullptr
        );

        // Получаем параметры проверки сертификатов.
        //
        // Указатель принадлежит SSL.
        // Отдельно освобождать его нельзя.
        auto* param =
            SSL_get0_param(ssl);

        if (!param)
        {
            return std::unexpected(
                setup_error()
            );
        }

        // =============================================
        // Проверка ожидаемого имени.
        //
        // SAN обязателен.
        //
        // Не допускаем fallback на устаревший Common Name.
        //
        // Не допускаем частичные wildcard:
        // например f*.example.com.
        //
        // Обычные корректные wildcard DNS-сертификаты
        // продолжают обрабатываться OpenSSL.
        // =============================================

        X509_VERIFY_PARAM_set_hostflags(
            param,

            X509_CHECK_FLAG_NEVER_CHECK_SUBJECT |
            X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS
        );

        if (url.literal())
        {
            // =========================================
            // IP literal.
            //
            // IP должен совпадать с iPAddress SAN.
            //
            // Не проверяем IP как произвольную DNS-строку
            // и не отправляем DNS SNI для IP literal.
            // =========================================

            if (
                X509_VERIFY_PARAM_set1_ip_asc(
                    param,
                    url.host().c_str()
                ) != 1
            )
            {
                return std::unexpected(
                    setup_error()
                );
            }
        }
        else
        {
            // =========================================
            // DNS hostname.
            //
            // SNI выбирает виртуальный сервер.
            //
            // SSL_set1_host устанавливает ожидаемое имя
            // для проверки подлинности сертификата.
            //
            // Это два разных механизма.
            //
            // Установка только SNI не подтверждает
            // подлинность удалённого сервера.
            // =========================================

            if (
                SSL_set_tlsext_host_name(
                    ssl,
                    url.host().c_str()
                ) != 1 ||

                SSL_set1_host(
                    ssl,
                    url.host().c_str()
                ) != 1
            )
            {
                return std::unexpected(
                    setup_error()
                );
            }
        }

        return {};
    }

    // ========================================================
    // Финальная проверка после handshake.
    // ========================================================

    Result<void> check_tls_peer(
        const SSL* ssl
    ) noexcept
    {
        if (
            !ssl ||
            SSL_is_server(ssl) ||
            !SSL_is_init_finished(ssl) ||

            (SSL_get_verify_mode(ssl) &
                SSL_VERIFY_PEER) == 0 ||

            SSL_get0_peer_certificate(ssl) == nullptr ||

            SSL_get_verify_result(ssl) != X509_V_OK
        )
        {
            return std::unexpected(
                make_error_code(
                    Errc::tls_peer_unverified
                )
            );
        }

        return {};
    }
}
