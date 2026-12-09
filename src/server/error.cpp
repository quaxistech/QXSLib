#include <qxs/server/server.hpp>

namespace qxs::server
{
    namespace
    {
        // Категория живёт до завершения процесса, поэтому error_code
        // безопасно хранить после уничтожения конкретного Server.
        class Category final : public std::error_category
        {
        public:
            const char* name() const noexcept override { return "qxs.server"; }
            std::string message(int value) const override
            {
                switch (static_cast<Errc>(value))
                {
                    case Errc::stale_handle: return "stale or closed session handle";
                    case Errc::queue_full: return "outgoing queue limit exceeded";
                    case Errc::invalid_message: return "invalid WebSocket message";
                    case Errc::invalid_response: return "invalid HTTP response";
                    case Errc::unsafe_socket_path: return "unsafe Unix socket path";
                    case Errc::peer_denied: return "peer denied";
                    case Errc::resource_limit: return "server resource limit exceeded";
                    case Errc::handler_failed: return "application handler failed";
                    case Errc::invalid_upgrade: return "invalid WebSocket upgrade";
                    case Errc::tls_configuration: return "TLS configuration failed";
                }
                return "unknown server error";
            }
        };
    }
    std::error_code make_error_code(Errc value) noexcept
    {
        static const Category category;
        return {static_cast<int>(value), category};
    }
}
