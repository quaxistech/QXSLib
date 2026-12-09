#include <qxs/net/tls.hpp>
#include <qxs/net/error.hpp>

#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/ssl/stream.hpp>

#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/x509v3.h>

#include <cstdlib>
#include <iostream>
#include <memory>
#include <string_view>

namespace
{
    using namespace qxs::net;

    void check(
        bool condition,
        std::string_view description
    )
    {
        if (!condition)
        {
            std::cerr
                << "FAILED: "
                << description
                << '\n';

            // В данном тестовом процессе используются
            // только локальные временные сертификаты.
            ERR_print_errors_fp(stderr);

            std::exit(EXIT_FAILURE);
        }
    }

    // ========================================================
    // RAII для объектов OpenSSL.
    //
    // decltype(&EVP_PKEY_free) получает тип указателя
    // на соответствующую функцию освобождения.
    //
    // unique_ptr позволяет использовать нестандартный
    // deleter вместо обычного delete.
    //
    // Объекты OpenSSL нельзя освобождать через delete,
    // поскольку они созданы средствами C-библиотеки.
    // ========================================================

    using Key =
        std::unique_ptr<
            EVP_PKEY,
            decltype(&EVP_PKEY_free)
        >;

    using Certificate =
        std::unique_ptr<
            X509,
            decltype(&X509_free)
        >;

    using Context =
        std::unique_ptr<
            SSL_CTX,
            decltype(&SSL_CTX_free)
        >;

    using Ssl =
        std::unique_ptr<
            SSL,
            decltype(&SSL_free)
        >;

    // ========================================================
    // Добавление X509 extension.
    // ========================================================

    void extension(
        X509* cert,
        int nid,
        const char* text
    )
    {
        X509V3_CTX context{};

        X509V3_set_ctx(
            &context,
            cert,
            cert,
            nullptr,
            nullptr,
            0
        );

        // X509V3_EXT_conf_nid имеет исторический char* API.
        //
        // Передаём изменяемую копию,
        // а не const_cast строкового литерала.
        std::string value(text);

        std::unique_ptr<
            X509_EXTENSION,
            decltype(&X509_EXTENSION_free)
        > ext(
            X509V3_EXT_conf_nid(
                nullptr,
                &context,
                nid,
                value.data()
            ),
            X509_EXTENSION_free
        );

        check(
            ext != nullptr &&
            X509_add_ext(
                cert,
                ext.get(),
                -1
            ) == 1,
            "certificate extension"
        );
    }

    // ========================================================
    // Генерация тестового сертификата.
    //
    // Никакие ключи не попадают в Git, файлы
    // или внешние сетевые запросы.
    //
    // Сертификат создаётся исключительно для локального
    // тестирования проверки TLS.
    // ========================================================

    Certificate make_certificate(
        EVP_PKEY* key,
        bool include_san
    )
    {
        Certificate cert(
            X509_new(),
            X509_free
        );

        check(
            cert != nullptr &&
            X509_set_version(cert.get(), 2) == 1,
            "X509 v3"
        );

        check(
            ASN1_INTEGER_set(
                X509_get_serialNumber(cert.get()),
                1
            ) == 1,
            "serial number"
        );

        // Сертификат действует с одной минуты назад
        // до одного часа вперёд.
        check(
            X509_gmtime_adj(
                X509_getm_notBefore(cert.get()),
                -60
            ) != nullptr &&

            X509_gmtime_adj(
                X509_getm_notAfter(cert.get()),
                3600
            ) != nullptr,

            "certificate validity"
        );

        check(
            X509_set_pubkey(
                cert.get(),
                key
            ) == 1,
            "certificate public key"
        );

        auto* name =
            X509_get_subject_name(cert.get());

        const unsigned char cn[] =
            "api.example.test";

        check(
            X509_NAME_add_entry_by_txt(
                name,
                "CN",
                MBSTRING_ASC,
                cn,
                -1,
                -1,
                0
            ) == 1 &&

            X509_set_issuer_name(
                cert.get(),
                name
            ) == 1,

            "certificate subject and issuer"
        );

        // Самоподписанный локальный trust anchor.
        extension(
            cert.get(),
            NID_basic_constraints,
            "critical,CA:TRUE"
        );

        extension(
            cert.get(),
            NID_key_usage,
            "critical,digitalSignature,keyCertSign"
        );

        extension(
            cert.get(),
            NID_ext_key_usage,
            "serverAuth"
        );

        if (include_san)
        {
            // Сертификат содержит два разных вида SAN:
            //
            // DNS hostname и IP address.
            extension(
                cert.get(),
                NID_subject_alt_name,
                "DNS:api.example.test,IP:127.0.0.1"
            );
        }

        check(
            X509_sign(
                cert.get(),
                key,
                EVP_sha256()
            ) > 0,
            "certificate signature"
        );

        return cert;
    }

    // ========================================================
    // Один шаг неблокирующего TLS handshake.
    // ========================================================

    bool step(
        SSL* ssl,
        bool& finished
    )
    {
        if (finished)
        {
            return true;
        }

        // SSL_get_error требует, чтобы очередь ошибок
        // текущего потока не содержала посторонних ошибок.
        ERR_clear_error();

        const int result =
            SSL_do_handshake(ssl);

        if (result == 1)
        {
            finished = true;

            return true;
        }

        const int error =
            SSL_get_error(ssl, result);

        // WANT_READ/WANT_WRITE не являются окончательным
        // отказом handshake.
        //
        // Они означают необходимость продолжения
        // обмена данными с противоположной стороной.
        return
            error == SSL_ERROR_WANT_READ ||
            error == SSL_ERROR_WANT_WRITE;
    }

    // ========================================================
    // Полноценный handshake через BIO pair.
    //
    // BIO pair — двусторонний канал в оперативной памяти.
    //
    // TLS работает по настоящему протоколу,
    // но не требует открытия TCP-порта.
    // ========================================================

    bool handshake(
        EVP_PKEY* key,
        X509* cert,
        std::string_view target,
        bool trust
    )
    {
        auto client_context =
            create_client_tls_context();

        check(
            client_context.has_value(),
            "TLS client context"
        );

        auto* client_native =
            (*client_context)->native_handle();

        check(
            SSL_CTX_get_min_proto_version(
                client_native
            ) == TLS1_2_VERSION,
            "TLS minimum 1.2"
        );

        if (trust)
        {
            // Добавляем локальный тестовый сертификат
            // непосредственно в trust store клиента.
            //
            // Это происходит до создания SSL connection.
            check(
                X509_STORE_add_cert(
                    SSL_CTX_get_cert_store(client_native),
                    cert
                ) == 1,
                "local trust anchor"
            );
        }

        Context server_context(
            SSL_CTX_new(TLS_server_method()),
            SSL_CTX_free
        );

        check(
            server_context != nullptr &&

            SSL_CTX_use_certificate(
                server_context.get(),
                cert
            ) == 1 &&

            SSL_CTX_use_PrivateKey(
                server_context.get(),
                key
            ) == 1 &&

            SSL_CTX_check_private_key(
                server_context.get()
            ) == 1,

            "local server identity"
        );

        Ssl client(
            SSL_new(client_native),
            SSL_free
        );

        Ssl server(
            SSL_new(server_context.get()),
            SSL_free
        );

        check(
            client && server,
            "SSL objects"
        );

        SSL_set_connect_state(client.get());

        SSL_set_accept_state(server.get());

        auto url = parse_url(target);

        check(
            url &&
            configure_client_tls(
                client.get(),
                *url
            ).has_value(),
            "configure peer identity"
        );

        check(
            !check_tls_peer(client.get()),
            "no verified peer before handshake"
        );

        BIO* client_bio = nullptr;

        BIO* server_bio = nullptr;

        check(
            BIO_new_bio_pair(
                &client_bio,
                0,
                &server_bio,
                0
            ) == 1,
            "BIO pair"
        );

        // SSL_set_bio передаёт владение BIO объекту SSL.
        //
        // После этого нельзя отдельно выполнять BIO_free
        // для этих указателей.
        SSL_set_bio(
            client.get(),
            client_bio,
            client_bio
        );

        SSL_set_bio(
            server.get(),
            server_bio,
            server_bio
        );

        bool client_done = false;

        bool server_done = false;

        // Ограничение итераций защищает тест
        // от бесконечного цикла при ошибке протокола.
        for (int i = 0; i < 1000; ++i)
        {
            if (
                !step(client.get(), client_done) ||
                !step(server.get(), server_done)
            )
            {
                return false;
            }

            if (client_done && server_done)
            {
                // Проверяем, что сервер получил
                // исходный DNS hostname через SNI.
                if (!url->literal())
                {
                    const char* sni =
                        SSL_get_servername(
                            server.get(),
                            TLSEXT_NAMETYPE_host_name
                        );

                    check(
                        sni != nullptr &&

                        std::string_view(sni) ==
                            url->host(),

                        "server received DNS SNI"
                    );
                }
                else
                {
                    check(
                        SSL_get_servername(
                            server.get(),
                            TLSEXT_NAMETYPE_host_name
                        ) == nullptr,
                        "no IP SNI"
                    );
                }

                return check_tls_peer(
                    client.get()
                ).has_value();
            }
        }

        check(
            false,
            "handshake iteration limit"
        );

        return false;
    }
}

int main()
{
    check(
        !create_client_tls_context(
            {
                .system_roots = false,
                .ca_file = {}
            }
        ),
        "reject empty trust configuration"
    );

    check(
        !create_client_tls_context(
            {
                .system_roots = false,
                .ca_file = "/nonexistent-qxslib-ca.pem"
            }
        ),
        "missing CA file"
    );

    auto plain = parse_url(
        "http://api.example.test/"
    );

    check(
        plain &&
        !configure_client_tls(nullptr, *plain),
        "reject null/plain TLS input"
    );

    // ========================================================
    // Проверяем также объект SSL stream Boost.Asio.
    //
    // Именно такой интерфейс впоследствии будет использоваться
    // в нашем WebSocket Client на Boost.Beast.
    // ========================================================

    auto context =
        create_client_tls_context();

    check(
        context.has_value(),
        "Asio TLS context"
    );

    boost::asio::io_context io;

    boost::asio::ssl::stream<
        boost::asio::ip::tcp::socket
    > stream(
        io,
        **context
    );

    auto secure = parse_url(
        "wss://api.example.test/"
    );

    check(
        secure &&
        configure_client_tls(
            stream.native_handle(),
            *secure
        ).has_value(),
        "Asio stream identity"
    );

    // Генерируем настоящий ECDSA private key для теста.
    //
    // EVP_PKEY_Q_keygen предоставляется OpenSSL 3.
    Key key(
        EVP_PKEY_Q_keygen(
            nullptr,
            nullptr,
            "EC",
            "prime256v1"
        ),
        EVP_PKEY_free
    );

    check(
        key != nullptr,
        "test key generation"
    );

    auto cert =
        make_certificate(key.get(), true);

    // Доверенный DNS SAN.
    check(
        handshake(
            key.get(),
            cert.get(),
            "https://api.example.test/",
            true
        ),
        "trusted DNS SAN succeeds"
    );

    // Доверенный IP SAN.
    check(
        handshake(
            key.get(),
            cert.get(),
            "https://127.0.0.1/",
            true
        ),
        "trusted IP SAN succeeds"
    );

    // Сертификат доверенный, но hostname неправильный.
    check(
        !handshake(
            key.get(),
            cert.get(),
            "https://other.example.test/",
            true
        ),
        "wrong hostname fails"
    );

    // Сертификат доверенный, но IP неправильный.
    check(
        !handshake(
            key.get(),
            cert.get(),
            "https://127.0.0.2/",
            true
        ),
        "wrong IP fails"
    );

    // Имя правильное, но сертификат недоверенный.
    check(
        !handshake(
            key.get(),
            cert.get(),
            "https://api.example.test/",
            false
        ),
        "untrusted certificate fails"
    );

    // Сертификат содержит правильный Common Name,
    // но не содержит SAN.
    //
    // Наш профиль намеренно запрещает CN fallback.
    auto no_san =
        make_certificate(key.get(), false);

    check(
        !handshake(
            key.get(),
            no_san.get(),
            "https://api.example.test/",
            true
        ),
        "CN-only certificate fails"
    );

    std::cout
        << "QXSLib TLS tests passed\n";

    return EXIT_SUCCESS;
}
