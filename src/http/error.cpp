#include <qxs/http/client.hpp>

namespace qxs::http
{
    namespace
    {
        class Category final : public std::error_category
        {
        public:
            const char* name() const noexcept override { return "qxs.http"; }

            std::string message(int value) const override
            {
                // Только статические сообщения. Никогда не включаем URL,
                // заголовки, тело, Location или произвольный CURL errorbuffer.
                switch (static_cast<Errc>(value))
                {
                    case Errc::invalid_request: return "Invalid HTTP request";
                    case Errc::invalid_header: return "Invalid HTTP header";
                    case Errc::request_limit: return "HTTP request limit exceeded";
                    case Errc::response_body_limit: return "HTTP response body limit exceeded";
                    case Errc::response_header_limit: return "HTTP response header limit exceeded";
                    case Errc::malformed_response: return "Malformed HTTP response";
                    case Errc::redirect_denied: return "HTTP redirect denied";
                    case Errc::redirect_loop: return "HTTP redirect loop";
                    case Errc::redirect_limit: return "HTTP redirect limit exceeded";
                    case Errc::peer_denied: return "HTTP peer denied";
                    case Errc::replay_denied: return "HTTP automatic replay denied";
                    case Errc::unsupported_runtime: return "Unsupported libcurl runtime";
                    case Errc::client_closed: return "HTTP client closed";
                }
                return "Unknown HTTP error";
            }
        };
    }

    std::error_code make_error_code(Errc error) noexcept
    {
        static const Category category;
        return {static_cast<int>(error), category};
    }
}
