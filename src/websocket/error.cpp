#include <qxs/websocket/client.hpp>

namespace qxs::websocket
{
    namespace
    {
        // Стандартная error_category сохраняет совместимость с Core и Net.
        // В текст ошибки не включаются URL, заголовки или ответы сервера.
        class Category final : public std::error_category
        {
        public:
            const char* name() const noexcept override { return "qxs.websocket"; }
            std::string message(int value) const override
            {
                switch (static_cast<Errc>(value))
                {
                    case Errc::not_open: return "WebSocket generation is not open";
                    case Errc::invalid_header: return "Invalid WebSocket request header";
                    case Errc::invalid_text: return "Invalid UTF-8 WebSocket text message";
                    case Errc::subprotocol_mismatch: return "WebSocket subprotocol mismatch";
                    case Errc::unsupported_extension: return "Unexpected WebSocket extension";
                    case Errc::peer_closed: return "WebSocket peer closed the connection";
                    case Errc::callback_failed: return "WebSocket callback threw an exception";
                }
                return "Unknown WebSocket error";
            }
        };
    }

    std::error_code make_error_code(Errc error) noexcept
    {
        static const Category category;
        return {static_cast<int>(error), category};
    }
}
