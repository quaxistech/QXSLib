#include <qxs/net/error.hpp>

#include <string>

namespace qxs::net
{
    namespace
    {
        class Category final : public std::error_category
        {
        public:

            const char* name() const noexcept override
            {
                return "qxs.net";
            }

            std::string message(int value) const override
            {
                switch (static_cast<Errc>(value))
                {
                    case Errc::invalid_url:
                        return "Invalid network URL";

                    case Errc::unsupported_scheme:
                        return "Unsupported URL scheme";

                    case Errc::origin_denied:
                        return "Origin denied by policy";

                    case Errc::address_denied:
                        return "Address denied by policy";

                    case Errc::invalid_resolution:
                        return "Invalid resolution result";

                    case Errc::too_many_endpoints:
                        return "Too many resolved endpoints";

                    case Errc::tls_setup_failed:
                        return "TLS setup failed";

                    case Errc::tls_peer_unverified:
                        return "TLS peer is not verified";
                }

                return "Unknown network error";
            }
        };
    }

    std::error_code make_error_code(Errc error) noexcept
    {
        // Категория живёт до завершения процесса,
        // а не до возврата функции.
        //
        // C++ гарантирует потокобезопасную инициализацию
        // локальных статических объектов.
        static const Category category;

        return {static_cast<int>(error), category};
    }
}
