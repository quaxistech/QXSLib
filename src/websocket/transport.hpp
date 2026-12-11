#pragma once

#include <qxs/websocket/client.hpp>
#include <boost/asio/ssl/context.hpp>
#include <boost/system/error_code.hpp>

namespace qxs::websocket::detail
{
    // Внутренний интерфейс нужен для единственного автомата состояний
    // клиента при двух разных шаблонных типах Beast stream. Публичный
    // интерфейс не экспортирует Beast, SSL stream или внутренний сокет.
    using Error = boost::system::error_code;
    using Done = std::function<void(Error)>;
    using ReadDone = std::function<void(Error, Message)>;

    class Transport
    {
    public:
        virtual ~Transport() = default;
        virtual void connect(const net::ResolvedEndpoint&, Done) = 0;
        virtual void connect_local(const net::UnixEndpoint&, Done) = 0;
        virtual Result<void> check_local(const net::UnixEndpoint&) = 0;
        virtual Result<void> configure_tls(const net::Url&) = 0;
        virtual void tls_handshake(Done) = 0;
        virtual Result<void> check_tls() = 0;
        virtual Result<void> check_peer(const net::ResolvedEndpoint&) = 0;
        virtual void upgrade(const net::Url&, const Request&, const Options&, Done) = 0;
        virtual Result<void> validate_upgrade(const std::string&) = 0;
        virtual unsigned upgrade_status() const noexcept = 0;
        virtual void read(ReadDone) = 0;
        virtual void write(const Message&, Done) = 0;
        virtual void close(Done) = 0;
        virtual void abort() noexcept = 0;
        virtual std::uint16_t close_code() const noexcept = 0;
    };

    std::unique_ptr<Transport> make_local(boost::asio::any_io_executor, std::size_t);
    std::unique_ptr<Transport> make_plain(boost::asio::any_io_executor, std::size_t);
    std::unique_ptr<Transport> make_tls(boost::asio::any_io_executor,
        boost::asio::ssl::context&, std::size_t);
}
