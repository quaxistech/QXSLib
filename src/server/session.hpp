#pragma once

#include "internal.hpp"
#include <boost/asio/awaitable.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/redirect_error.hpp>
#include <boost/asio/ssl/stream.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/websocket.hpp>
#include <boost/beast/websocket/ssl.hpp>
#include <openssl/x509.h>
#include <openssl/evp.h>
#include <type_traits>

namespace qxs::server::detail
{
    namespace beast = boost::beast;
    namespace http = beast::http;
    namespace ws = beast::websocket;
    using RawRequest = http::request<http::string_body>;

    inline std::string_view view(beast::string_view value) noexcept
    { return {value.data(), value.size()}; }

    // Строгий, документированный профиль HTTP/1.1 endpoint, а не прокси.
    // Не принимаем chunked/trailers: различия обработки trailer в Beast
    // 1.83 и 1.90 не должны менять семантику авторизации приложения.
    // Код 0 означает, что заголовок допустим для дальнейшего чтения.
    inline unsigned request_status(const RawRequest& raw, const Options& o) noexcept
    {
        if (raw.version() != 11) return 505;
        if (!token(view(raw.method_string())) || !valid_target(view(raw.target()))) return 400;
        if (raw.method() == http::verb::connect || raw.method() == http::verb::trace) return 405;
        if (raw.find(http::field::expect) != raw.end()) return 417;
        if (raw.find(http::field::transfer_encoding) != raw.end() || raw.find(http::field::trailer) != raw.end()) return 400;
        // Даже если парсер допускает эквивалентные значения CL в списке,
        // наш профиль принимает одно десятичное значение без запятых.
        if (const auto length = raw.find(http::field::content_length); length != raw.end())
        {
            const auto digits = view(length->value());
            if (digits.empty()) return 400;
            for (char c : digits) if (c < '0' || c > '9') return 400;
        }
        const auto host = raw.find(http::field::host);
        if (host == raw.end() || !valid_host(view(host->value()))) return 400;
        if (!o.allowed_hosts.empty())
        {
            bool allowed = false;
            for (const auto& candidate : o.allowed_hosts)
                if (equal_ascii(candidate, view(host->value()))) { allowed = true; break; }
            if (!allowed) return 421;
        }
        if (const auto encoding = raw.find(http::field::content_encoding); encoding != raw.end() &&
            !equal_ascii(view(encoding->value()), "identity")) return 415;
        std::size_t count = 0;
        for (auto it = raw.begin(); it != raw.end(); ++it)
        {
            if (++count > o.max_header_fields) return 431;
            if (!token(view(it->name_string())) || !header_value(view(it->value()))) return 400;
            // Не объединяем неоднозначные поля Authorization/Host/CL и т.п.
            // Строгий профиль отклоняет любые повторные request fields.
            for (auto prev = raw.begin(); prev != it; ++prev)
                if (equal_ascii(view(prev->name_string()), view(it->name_string()))) return 400;
        }
        return 0;
    }
    inline Request convert_request(RawRequest& raw, const Peer& peer)
    {
        Request result;
        result.peer = peer;
        result.method = std::string(view(raw.method_string()));
        result.target = std::string(view(raw.target()));
        for (const auto& field : raw)
            result.headers.push_back({std::string(view(field.name_string())), std::string(view(field.value()))});
        result.body = std::move(raw.body());
        return result;
    }
    inline Response error_response(unsigned status)
    {
        // Никаких сырых ошибок парсера и отражения недоверенных данных.
        Response response; response.status = status; response.close = true;
        return response;
    }
    inline std::error_code io_error(Error error) noexcept
    {
        if (error == beast::error::timeout || error == asio::error::timed_out)
            return ec(std::errc::timed_out);
        return native(error);
    }

    // Coroutine хранит parser/serializer и локальные буферы в собственном
    // frame до завершения co_await. Это не отдельный поток: каждый suspend
    // освобождает strand для других соединений. Две coroutine нужны только
    // в WS режиме: одна читает, вторая последовательно пишет или закрывает.
    template<class Stream>
    class SessionImpl final : public Session
    {
        using Awaitable = asio::awaitable<void>;
        using BoolAwaitable = asio::awaitable<bool>;
        static constexpr bool encrypted = std::is_same_v<Stream, ssl::stream<Tcp::socket>>;
        enum class Phase { initial, tls, http_read, application, http_write, upgrade, websocket, transport_close, done };
    public:
        template<class... Args>
        SessionImpl(std::shared_ptr<State> owner, Peer peer, Args&&... args)
            : Session(std::move(owner), std::move(peer)), socket_(std::forward<Args>(args)...),
              phase_timer_(owner_->strand), reply_timer_(owner_->strand),
              http_buffer_(owner_->options.max_header_bytes + 8192),
              message_buffer_(owner_->options.max_message_bytes) {}
        void start() noexcept override
        {
            try
            {
                // Coroutine member хранит this, completion handler удерживает
                // shared_ptr на весь срок жизни этой операции.
                auto self = this_ptr();
                asio::co_spawn(owner_->strand, run(), [self](std::exception_ptr error)
                { if (error) self->handle_exception(error); });
            }
            catch (...) { finish({Stage::accept, exception_code()}); }
        }
        void drain() noexcept override
        {
            if (finished_) return;
            draining_ = true;
            if (phase_ == Phase::websocket) pump();
            else if (phase_ != Phase::application && phase_ != Phase::http_write && phase_ != Phase::transport_close)
                finish({Stage::shutdown, ec(std::errc::operation_canceled)});
        }
        void abort(Failure failure) noexcept override { finish(failure); }
    private:
        std::shared_ptr<SessionImpl> this_ptr()
        { return std::static_pointer_cast<SessionImpl>(shared_from_this()); }
        auto& stream() noexcept { return socket_.next_layer(); }
        auto& lowest() noexcept { return beast::get_lowest_layer(socket_); }
        const Options& options() const noexcept { return owner_->options; }
        static auto wait(Error& error) { return asio::redirect_error(asio::use_awaitable, error); }

        // Один phase timer для последовательных HTTP/TLS стадий, записи WS
        // и локального WS close. Входящий WS idle контролирует сам Beast.
        // Epoch инвалидирует уже поставленные в очередь timer completions.
        void disarm() noexcept
        {
            ++timer_epoch_;
            try { static_cast<void>(phase_timer_.cancel()); } catch (...) {}
        }
        void arm(Clock::time_point deadline, Stage stage)
        {
            disarm(); deadline_ = deadline; stage_ = stage;
            const auto epoch = timer_epoch_;
            phase_timer_.expires_at(deadline);
            phase_timer_.async_wait([self = this_ptr(), epoch, stage](Error error)
            {
                if (!error && !self->finished_ && self->timer_epoch_ == epoch)
                    self->finish({stage, ec(std::errc::timed_out)});
            });
        }
        void arm(std::chrono::milliseconds timeout, Stage stage)
        { arm(Clock::now() + timeout, stage); }
        bool check_stage() noexcept
        {
            if (finished_) return false;
            // Socket completion может опередить готовый timer handler.
            if (Clock::now() >= deadline_)
            { finish({stage_, ec(std::errc::timed_out)}); return false; }
            if (owner_->requested.load() == 2)
            { finish({Stage::shutdown, ec(std::errc::operation_canceled)}); return false; }
            return true;
        }
        bool stage_done() noexcept
        {
            if (!check_stage()) return false;
            disarm(); return true;
        }
        void cancel_reply_timer() noexcept
        { try { static_cast<void>(reply_timer_.cancel()); } catch (...) {} }
        void handle_exception(std::exception_ptr error) noexcept
        {
            try { std::rethrow_exception(error); }
            catch (...) { finish({stage_, exception_code()}); }
        }
        void notify_close() noexcept
        {
            if (opened_ && finished_ && !writer_running_ && !closed_notified_)
            { closed_notified_ = true; owner_->notify_closed(peer_.id, terminal_); }
        }
        void finish(Failure failure) noexcept
        {
            if (finished_) return;
            finished_ = true; terminal_ = failure; phase_ = Phase::done;
            // Сначала закрываем admission, затем транспорт. Активный write
            // продолжает владеть payload до своего completion handler.
            seal_mailbox(); disarm(); cancel_reply_timer();
            Error ignored; lowest().close(ignored);
            const auto reason = failure.code ? failure.code : ec(std::errc::operation_canceled);
            discard_queue(reason);
            if (failure.code && failure.code != ec(std::errc::operation_canceled)) owner_->report(peer_.id, failure);
            owner_->remove(peer_.id); notify_close();
        }
        void wake() noexcept override
        {
            if (finished_) return;
            if (phase_ == Phase::application) cancel_reply_timer();
            else if (phase_ == Phase::websocket) pump();
        }
        bool stopped_before_request() noexcept
        {
            if (finished_) return true;
            if (owner_->requested.load() != 0)
            { finish({Stage::shutdown, ec(std::errc::operation_canceled)}); return true; }
            return false;
        }
        BoolAwaitable tls_handshake()
        {
            if constexpr (encrypted)
            {
                phase_ = Phase::tls; arm(options().handshake_timeout, Stage::tls);
                Error error;
                co_await stream().async_handshake(ssl::stream_base::server, wait(error));
                if (!stage_done()) co_return false;
                if (error) { finish({Stage::tls, io_error(error)}); co_return false; }
                if (!options().tls->client_ca_file.empty())
                {
                    // Проверка цепочки выполнена TLS handshake. Fingerprint
                    // позволяет приложению авторизовать конкретную identity.
                    SSL* ssl_handle = stream().native_handle();
                    using Cert = std::unique_ptr<X509, decltype(&X509_free)>;
                    Cert cert(SSL_get1_peer_certificate(ssl_handle), &X509_free);
                    unsigned char digest[EVP_MAX_MD_SIZE]{}; unsigned int length = 0;
                    if (!cert || SSL_get_verify_result(ssl_handle) != X509_V_OK ||
                        X509_digest(cert.get(), EVP_sha256(), digest, &length) != 1 || length != 32)
                    { finish({Stage::tls, make_error_code(Errc::peer_denied)}); co_return false; }
                    constexpr char hex[] = "0123456789abcdef";
                    peer_.certificate_sha256.reserve(64);
                    for (unsigned int i = 0; i < length; ++i)
                    { peer_.certificate_sha256 += hex[digest[i] >> 4]; peer_.certificate_sha256 += hex[digest[i] & 15]; }
                }
            }
            co_return !finished_;
        }
        Awaitable shutdown_transport()
        {
            if (finished_) co_return;
            phase_ = Phase::transport_close;
            if constexpr (encrypted)
            {
                arm(options().close_timeout, Stage::close);
                Error error;
                co_await stream().async_shutdown(wait(error));
                if (!stage_done()) co_return;
                // TLS close_notify ожидается; stream_truncated сохраняем
                // как диагностику, хотя HTTP response уже записан.
                if (error) { finish({Stage::close, io_error(error)}); co_return; }
            }
            else
            { Error ignored; lowest().shutdown(asio::socket_base::shutdown_send, ignored); }
            finish({Stage::close, {}});
        }
        BoolAwaitable write_http(Response response, bool head, bool keep)
        {
            if (finished_) co_return false;
            phase_ = Phase::http_write; arm(options().write_timeout, Stage::http_write);
            http::response<http::string_body> raw;
            raw.version(11); raw.result(response.status);
            for (const auto& field : response.headers) raw.insert(field.name, field.value);
            raw.body() = std::move(response.body); raw.keep_alive(keep);
            // HEAD сохраняет длину GET representation. 204/304 без framing.
            if (response.status != 204 && response.status != 304) raw.content_length(raw.body().size());
            Error error;
            if (head)
            {
                http::response_serializer<http::string_body> serializer(raw);
                co_await http::async_write_header(stream(), serializer, wait(error));
            }
            else co_await http::async_write(stream(), raw, wait(error));
            if (!stage_done()) co_return false;
            if (error) { finish({Stage::http_write, io_error(error)}); co_return false; }
            owner_->counters.http_responses.fetch_add(1); co_return true;
        }
        Awaitable reject_http(unsigned status, std::error_code reason, bool head = false)
        {
            if (finished_) co_return;
            owner_->report(peer_.id, {Stage::http_read, reason});
            if (co_await write_http(error_response(status), head, false)) co_await shutdown_transport();
        }
        static unsigned parser_status(Error error) noexcept
        {
            if (error == http::error::body_limit) return 413;
            if (error == http::error::header_limit || error == http::error::buffer_overflow) return 431;
            return 400;
        }
        asio::awaitable<Response> dispatch_http(Request request)
        {
            phase_ = Phase::application; stage_ = Stage::application;
            const auto deadline = Clock::now() + options().application_timeout;
            open_reply(++request_epoch_, deadline);
            try
            {
                if (owner_->handlers.http) owner_->handlers.http(std::move(request), reply_handle(request_epoch_));
                else { static_cast<void>(take_reply(true)); co_return error_response(404); }
            }
            catch (...)
            {
                static_cast<void>(take_reply(true));
                owner_->report(peer_.id, {Stage::application, exception_code()});
                co_return error_response(500);
            }
            // Таймер — notification primitive и абсолютный deadline.
            // Никакого блокирующего condition_variable в I/O потоке.
            for (;;)
            {
                if (finished_ || owner_->requested.load() == 2)
                { static_cast<void>(take_reply(true)); co_return error_response(503); }
                if (Clock::now() >= deadline)
                {
                    static_cast<void>(take_reply(true));
                    owner_->report(peer_.id, {Stage::application, ec(std::errc::timed_out)});
                    co_return error_response(504);
                }
                if (auto response = take_reply()) co_return std::move(*response);
                reply_timer_.expires_at(deadline);
                Error error;
                co_await reply_timer_.async_wait(wait(error));
                if (error && error != asio::error::operation_aborted)
                {
                    static_cast<void>(take_reply(true));
                    owner_->report(peer_.id, {Stage::application, native(error)});
                    co_return error_response(500);
                }
                // Любой wake может быть запоздалым: проверяем mailbox снова.
            }
        }
        Awaitable upgrade(RawRequest& raw, Request request)
        {
            phase_ = Phase::upgrade; stage_ = Stage::upgrade;
            // async_accept(req) не принимает остаток прочитанного HTTP буфера.
            // Не теряем эти байты молча: ранние WS frames и pipelined HTTP
            // перед 101 в данном профиле являются ошибкой клиента.
            if (!request.body.empty() || http_buffer_.size() != 0 || !ws::is_upgrade(raw))
            { co_await reject_http(400, make_error_code(Errc::invalid_upgrade)); co_return; }
            const auto protocol = raw.find(http::field::sec_websocket_protocol);
            const auto offered = protocol == raw.end() ? std::string_view{} : view(protocol->value());
            if ((protocol != raw.end() && offered.empty()) || !offered_protocol(offered, {}))
            { co_await reject_http(400, make_error_code(Errc::invalid_upgrade)); co_return; }
            UpgradeDecision decision;
            const auto deadline = Clock::now() + options().handshake_timeout;
            try { if (owner_->handlers.upgrade) decision = owner_->handlers.upgrade(request); }
            catch (...)
            {
                // C++ запрещает co_await внутри catch; сохраняем решение.
                owner_->report(peer_.id, {Stage::application, exception_code()}); decision = {false, {}, 500};
            }
            if (stopped_before_request()) co_return;
            if (Clock::now() >= deadline)
            { finish({Stage::upgrade, ec(std::errc::timed_out)}); co_return; }
            if (!decision.accept)
            {
                const unsigned status = decision.reject_status >= 400 && decision.reject_status <= 599 ? decision.reject_status : 500;
                if (co_await write_http(error_response(status), false, false)) co_await shutdown_transport();
                co_return;
            }
            if (!offered_protocol(offered, decision.subprotocol))
            { co_await reject_http(500, make_error_code(Errc::invalid_upgrade)); co_return; }
            socket_.read_message_max(options().max_message_bytes);
            socket_.auto_fragment(true);
            socket_.set_option(ws::stream_base::timeout{options().handshake_timeout, options().idle_timeout, true});
            if (!decision.subprotocol.empty())
                socket_.set_option(ws::stream_base::decorator([protocol_name = std::move(decision.subprotocol)](ws::response_type& response)
                { response.set(http::field::sec_websocket_protocol, protocol_name); }));
            arm(deadline, Stage::upgrade);
            Error error;
            co_await socket_.async_accept(raw, wait(error));
            if (!stage_done()) co_return;
            if (error) { finish({Stage::upgrade, io_error(error)}); co_return; }
            // Drain мог поступить пока upgrade находился в I/O. Не
            // открываем admission нового WebSocket после запроса stop.
            if (stopped_before_request()) co_return;
            phase_ = Phase::websocket; stage_ = Stage::ws_read; opened_ = true; open_websocket();
            owner_->counters.websocket_opened.fetch_add(1);
            try { if (owner_->handlers.opened) owner_->handlers.opened(websocket_handle(), request); }
            catch (...) { finish({Stage::application, exception_code()}); co_return; }
            // Upgrade request принадлежит библиотеке только на callback.
            request = Request{}; pump(); co_await read_websocket();
        }
        Awaitable run()
        {
            if (stopped_before_request() || !(co_await tls_handshake())) co_return;
            for (std::size_t count = 0; count < options().max_requests_per_connection; ++count)
            {
                if (stopped_before_request()) co_return;
                phase_ = Phase::http_read; arm(options().read_timeout, Stage::http_read);
                http::request_parser<http::string_body> parser;
                parser.header_limit(static_cast<std::uint32_t>(options().max_header_bytes));
                parser.body_limit(options().max_request_bytes);
                Error error;
                co_await http::async_read_header(stream(), http_buffer_, parser, wait(error));
                if (!check_stage()) co_return;
                if (error)
                {
                    disarm();
                    if (error == http::error::end_of_stream) co_await shutdown_transport();
                    else if (error == asio::error::connection_reset || error == asio::error::eof)
                        finish({Stage::http_read, io_error(error)});
                    else co_await reject_http(parser_status(error), io_error(error));
                    co_return;
                }
                auto& raw = parser.get();
                const bool head = raw.method() == http::verb::head;
                if (const auto status = request_status(raw, options()); status != 0)
                { disarm(); co_await reject_http(status, ec(std::errc::protocol_error), head); co_return; }
                if (!parser.is_done())
                {
                    // Тот же deadline: медленная передача body не получает
                    // новый полный бюджет после прочитанного header.
                    co_await http::async_read(stream(), http_buffer_, parser, wait(error));
                    if (!check_stage()) co_return;
                    if (error) { disarm(); co_await reject_http(parser_status(error), io_error(error), head); co_return; }
                }
                if (!stage_done() || stopped_before_request()) co_return;
                owner_->counters.http_requests.fetch_add(1);
                const bool upgrade_requested = ws::is_upgrade(raw) || raw.find(http::field::upgrade) != raw.end() ||
                    raw.find(http::field::sec_websocket_key) != raw.end() || raw.find(http::field::sec_websocket_protocol) != raw.end();
                auto request = convert_request(raw, peer_);
                if (upgrade_requested) { co_await upgrade(raw, std::move(request)); co_return; }
                const bool request_keep = raw.keep_alive() && count + 1 < options().max_requests_per_connection;
                auto response = co_await dispatch_http(std::move(request));
                if (finished_) co_return;
                if (owner_->requested.load() == 2)
                { finish({Stage::shutdown, ec(std::errc::operation_canceled)}); co_return; }
                const bool keep = request_keep && !response.close && !draining_ && owner_->requested.load() == 0;
                if (!(co_await write_http(std::move(response), head, keep))) co_return;
                if (!keep || draining_ || owner_->requested.load() != 0)
                { co_await shutdown_transport(); co_return; }
            }
            co_await shutdown_transport();
        }
        Awaitable read_websocket()
        {
            while (!finished_ && !closing_ws_)
            {
                Error error;
                co_await socket_.async_read(message_buffer_, wait(error));
                if (finished_) co_return;
                // При локальном close outstanding read может завершиться
                // operation_aborted; закрывающая coroutine владеет результатом.
                if (closing_ws_)
                {
                    if (error && error != asio::error::operation_aborted && error != ws::error::closed)
                        finish({Stage::ws_read, io_error(error)});
                    co_return;
                }
                if (error)
                {
                    if (error == ws::error::closed)
                        finish({Stage::ws_read, {}, static_cast<std::uint16_t>(socket_.reason().code)});
                    else finish({Stage::ws_read, io_error(error)});
                    co_return;
                }
                if (owner_->requested.load() == 2)
                { finish({Stage::shutdown, ec(std::errc::operation_canceled)}); co_return; }
                if (wants_close()) { pump(); co_return; }
                Message message{socket_.got_text() ? MessageKind::text : MessageKind::binary,
                                beast::buffers_to_string(message_buffer_.data())};
                message_buffer_.consume(message_buffer_.size());
                owner_->counters.messages_received.fetch_add(1);
                try { if (owner_->handlers.message) owner_->handlers.message(websocket_handle(), std::move(message)); }
                catch (...) { finish({Stage::application, exception_code()}); co_return; }
                pump(); // outstanding read для автоматического Ping/Pong.
            }
        }
        void pump() noexcept
        {
            if (finished_ || phase_ != Phase::websocket || writer_running_) return;
            if (!wants_close() && !has_send()) return;
            writer_running_ = true;
            try
            {
                auto self = this_ptr();
                asio::co_spawn(owner_->strand, write_websocket(), [self](std::exception_ptr error)
                {
                    self->writer_running_ = false;
                    if (error) self->handle_exception(error);
                    if (self->finished_) self->notify_close();
                    else self->pump(); // wake мог поступить до completion coroutine.
                });
            }
            catch (...) { writer_running_ = false; finish({Stage::ws_write, exception_code()}); }
        }
        Awaitable write_websocket()
        {
            while (!finished_)
            {
                if (owner_->requested.load() == 2)
                { finish({Stage::shutdown, ec(std::errc::operation_canceled)}); co_return; }
                if (wants_close())
                {
                    discard_queue(ec(std::errc::operation_canceled)); closing_ws_ = true;
                    arm(options().close_timeout, Stage::close);
                    Error error;
                    co_await socket_.async_close(ws::close_code::normal, wait(error));
                    if (!stage_done()) co_return;
                    finish({Stage::close, error && error != ws::error::closed ? io_error(error) : std::error_code{},
                            static_cast<std::uint16_t>(socket_.reason().code)});
                    co_return;
                }
                auto pending = pop_send();
                if (!pending) co_return;
                if (Clock::now() >= pending->deadline)
                { complete(std::move(*pending), {Delivery::not_sent, ec(std::errc::timed_out)}); continue; }
                SendResult result{Delivery::not_sent, {}};
                bool fatal = false;
                try
                {
                    arm(pending->deadline, Stage::ws_write);
                    socket_.text(pending->message.kind == MessageKind::text);
                    result.delivery = Delivery::possibly_sent;
                    Error error;
                    co_await socket_.async_write(asio::buffer(pending->message.data), wait(error));
                    if (!stage_done())
                    { result.error = terminal_.code ? terminal_.code : ec(std::errc::operation_canceled); fatal = true; }
                    else if (error) { result.error = io_error(error); fatal = true; }
                    else result.delivery = Delivery::written;
                }
                catch (...) { result.error = exception_code(); fatal = true; }
                // Сначала закрываем admission на fatal, иначе reentrant callback
                // мог бы принять новые записи в уже повреждённый WS поток.
                if (fatal && !finished_) finish({Stage::ws_write, result.error});
                complete(std::move(*pending), result);
                if (fatal) co_return;
            }
        }
        // false — отключаем permessage-deflate. Для Unix socket подходит
        // официальный generic teardown basic_stream_socket<Protocol,Executor>.
        ws::stream<Stream, false> socket_;
        asio::steady_timer phase_timer_, reply_timer_;
        beast::flat_buffer http_buffer_, message_buffer_;
        Phase phase_ = Phase::initial;
        Stage stage_ = Stage::accept;
        Clock::time_point deadline_{};
        std::uint64_t timer_epoch_ = 0, request_epoch_ = 0;
        bool finished_ = false, draining_ = false, opened_ = false,
            closing_ws_ = false, writer_running_ = false, closed_notified_ = false;
        Failure terminal_;
    };
}
