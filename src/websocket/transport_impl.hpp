#pragma once

#include "transport.hpp"
#include <qxs/net/error.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/connect.hpp>
#include <boost/asio/local/stream_protocol.hpp>
#include <boost/asio/ssl/stream.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/websocket.hpp>
#include <boost/beast/websocket/ssl.hpp>

#include <algorithm>
#include <type_traits>
#include <utility>

namespace qxs::websocket::detail
{
    namespace asio = boost::asio;
    namespace beast = boost::beast;
    namespace ws = beast::websocket;
    using Tcp = asio::ip::tcp;

    using LocalSocket = asio::local::stream_protocol::socket;
    // Тот же Beast transport, что используется QXS::server для Unix.
    template <bool Secure, bool Local = false>
    class Stream final : public Transport
    {
        static_assert(!Secure || !Local);
        using Socket = std::conditional_t<Local, LocalSocket, Tcp::socket>;
        using Layer = std::conditional_t<Secure, asio::ssl::stream<Socket>, Socket>;
        // false полностью исключает permessage-deflate: нет распаковки
        // недоверенных сообщений и скрытой зависимости от компрессии.
        ws::stream<Layer, false> stream_;
        beast::flat_buffer buffer_;
        ws::response_type response_;

        Socket& socket() noexcept { return beast::get_lowest_layer(stream_); }

    public:
        Stream(asio::any_io_executor ex, std::size_t limit) requires (!Secure)
            : stream_(std::move(ex)), buffer_(limit)
        {
            stream_.read_message_max(limit);
            stream_.secure_prng(true);
        }

        Stream(asio::any_io_executor ex, asio::ssl::context& tls, std::size_t limit) requires Secure
            : stream_(std::move(ex), tls), buffer_(limit)
        {
            stream_.read_message_max(limit);
            stream_.secure_prng(true);
        }

        void connect(const net::ResolvedEndpoint& resolved, Done done) override
        {
            // async_connect перебирает только утверждённые endpoints. Ни
            // hostname, ни системный DNS повторно в Asio не передаются.
            if constexpr (!Local)
                asio::async_connect(socket(), resolved.addresses(),
                    [done = std::move(done)](Error ec, const Tcp::endpoint&) { done(ec); });
            else asio::post(stream_.get_executor(), [done = std::move(done)] { done(boost::system::errc::make_error_code(boost::system::errc::invalid_argument)); });
        }

        void connect_local(const net::UnixEndpoint& endpoint, Done done) override
        {
            if constexpr (Local) socket().async_connect(asio::local::stream_protocol::endpoint(endpoint.path), std::move(done));
            else asio::post(stream_.get_executor(), [done = std::move(done)] { done(boost::system::errc::make_error_code(boost::system::errc::invalid_argument)); });
        }
        Result<void> check_local(const net::UnixEndpoint& endpoint) override
        {
            if constexpr (Local) return net::check_unix_peer(socket().native_handle(), endpoint);
            return std::unexpected(std::make_error_code(std::errc::invalid_argument));
        }
        Result<void> check_peer(const net::ResolvedEndpoint& resolved) override
        {
            if constexpr (!Local)
            {
                Error ec;
                const auto peer = socket().remote_endpoint(ec);
                if (ec) return std::unexpected(static_cast<std::error_code>(ec));
                if (!resolved.allows_peer(peer)) return std::unexpected(net::make_error_code(net::Errc::address_denied));
                return {};
            }
            return std::unexpected(std::make_error_code(std::errc::invalid_argument));
        }

        Result<void> configure_tls(const net::Url& url) override
        {
            if constexpr (Secure)
                return net::configure_client_tls(stream_.next_layer().native_handle(), url);
            return {};
        }

        void tls_handshake(Done done) override
        {
            if constexpr (Secure)
                stream_.next_layer().async_handshake(asio::ssl::stream_base::client, std::move(done));
            else
                asio::post(stream_.get_executor(), [done = std::move(done)] { done({}); });
        }

        Result<void> check_tls() override
        {
            if constexpr (Secure) return net::check_tls_peer(stream_.next_layer().native_handle());
            return {};
        }

        void upgrade(const net::Url& url, const Request& request,
            const Options& options, Done done) override
        {
            // Тайм-аут всего DNS/TCP/TLS/upgrade отдельно обеспечивается
            // State. Beast отвечает за idle/ping и close handshake.
            stream_.set_option(ws::stream_base::timeout{
                std::max(options.connect_timeout, options.close_timeout), options.idle_timeout, true});
            // Decorator живёт в stream, а Request — в State до окончания
            // всех операций stream. Служебные поля генерирует сам Beast.
            stream_.set_option(ws::stream_base::decorator(
                [&request](ws::request_type& message)
                {
                    for (const auto& h : request.headers) message.set(h.name, h.value);
                    if (!request.subprotocol.empty())
                        message.set(beast::http::field::sec_websocket_protocol, request.subprotocol);
                }));
            response_.result(0); // Не выдаём default HTTP status за полученный ответ.
            stream_.async_handshake(response_, url.authority(), url.target(), std::move(done));
        }

        unsigned upgrade_status() const noexcept override { return response_.result_int(); }

        Result<void> validate_upgrade(const std::string& expected) override
        {
            const bool extension = response_.count(beast::http::field::sec_websocket_extensions) != 0;
            const auto field = beast::http::field::sec_websocket_protocol;
            const bool valid = expected.empty() ? response_.count(field) == 0 :
                response_.count(field) == 1 && response_[field] == expected;
            // HTTP response нужен только для проверки согласованного
            // протокола. Не удерживаем заголовки/body после upgrade.
            response_ = {};
            if (extension) return std::unexpected(make_error_code(Errc::unsupported_extension));
            if (!valid) return std::unexpected(make_error_code(Errc::subprotocol_mismatch));
            return {};
        }

        void read(ReadDone done) override
        {
            stream_.async_read(buffer_, [this, done = std::move(done)](Error ec, std::size_t)
            {
                Message message;
                if (!ec)
                {
                    try
                    {
                        message.text = stream_.got_text();
                        message.data = beast::buffers_to_string(buffer_.data());
                    }
                    catch (const std::bad_alloc&)
                    {
                        ec = boost::system::errc::make_error_code(boost::system::errc::not_enough_memory);
                    }
                    catch (...)
                    {
                        ec = boost::system::errc::make_error_code(boost::system::errc::io_error);
                    }
                }
                buffer_.consume(buffer_.size());
                done(ec, std::move(message));
            });
        }

        void write(const Message& message, Done done) override
        {
            stream_.text(message.text);
            stream_.async_write(asio::buffer(message.data),
                [done = std::move(done)](Error ec, std::size_t) { done(ec); });
        }

        void close(Done done) override
        {
            stream_.async_close(ws::close_code::normal, std::move(done));
        }

        void abort() noexcept override
        {
            Error ignored;
            socket().cancel(ignored);
            socket().close(ignored);
        }

        std::uint16_t close_code() const noexcept override
        {
            return static_cast<std::uint16_t>(stream_.reason().code);
        }
    };
}
