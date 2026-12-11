#include <qxs/websocket/client.hpp>
#include <qxs/net/error.hpp>
#include <qxs/net/resolver.hpp>
#include "transport.hpp"

#include <boost/asio/post.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/strand.hpp>
#include <boost/beast/core/error.hpp>
#include <boost/beast/websocket/error.hpp>
#include <boost/system/system_error.hpp>

#include <algorithm>
#include <array>
#include <list>
#include <limits>
#include <mutex>
#include <optional>
#include <random>
#include <string_view>
#include <utility>

namespace qxs::websocket
{
    namespace asio = boost::asio;
    namespace ws = boost::beast::websocket;
    using Clock = net::Deadline::Clock;
    using namespace std::chrono_literals;

    namespace
    {
        std::error_code err(std::errc value) noexcept { return std::make_error_code(value); }

        // Только статические категории и коды: exception.what() может
        // содержать конфиденциальные данные и не попадает в диагностику.
        std::error_code exception_code() noexcept
        {
            try { throw; }
            catch (const std::bad_alloc&) { return err(std::errc::not_enough_memory); }
            catch (const boost::system::system_error& e) { return static_cast<std::error_code>(e.code()); }
            catch (const std::system_error& e) { return e.code(); }
            catch (...) { return err(std::errc::io_error); }
        }

        std::error_code transport_error(detail::Error ec) noexcept
        {
            if (ec == boost::beast::error::timeout || ec == asio::error::timed_out) return err(std::errc::timed_out);
            if (ec == asio::error::operation_aborted) return err(std::errc::operation_canceled);
            return static_cast<std::error_code>(ec);
        }

        bool token(std::string_view value) noexcept
        {
            if (value.empty()) return false;
            for (const char c : value)
                if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                    (c >= '0' && c <= '9') || std::string_view("!#$%&'*+-.^_`|~").find(c) != std::string_view::npos))
                    return false;
            return true;
        }

        std::string lower(std::string value)
        {
            for (auto& c : value)
                if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
            return value;
        }

        // RFC 3629: исключаем overlong, surrogate code points, значения
        // выше U+10FFFF и обрезанные последовательности. Beast проверяет
        // входящий текст; исходящий текст проверяем ДО admission.
        bool utf8(std::string_view text) noexcept
        {
            std::size_t i = 0;
            while (i < text.size())
            {
                const auto lead = static_cast<unsigned char>(text[i++]);
                if (lead < 0x80) continue;
                unsigned extra = 0;
                std::uint32_t value = 0;
                std::uint32_t minimum = 0;
                if (lead >= 0xc2 && lead <= 0xdf) { extra = 1; value = lead & 0x1fU; minimum = 0x80; }
                else if (lead >= 0xe0 && lead <= 0xef) { extra = 2; value = lead & 0x0fU; minimum = 0x800; }
                else if (lead >= 0xf0 && lead <= 0xf4) { extra = 3; value = lead & 0x07U; minimum = 0x10000; }
                else return false;
                if (extra > text.size() - i) return false;
                while (extra-- != 0)
                {
                    const auto byte = static_cast<unsigned char>(text[i++]);
                    if ((byte & 0xc0U) != 0x80U) return false;
                    value = (value << 6) | (byte & 0x3fU);
                }
                if (value < minimum || value > 0x10ffffU || (value >= 0xd800U && value <= 0xdfffU)) return false;
            }
            return true;
        }

        Result<void> validate_request(const Request& request)
        {
            // Ограничиваем число и суммарный размер до создания HTTP fields.
            if (request.headers.size() > 64 || request.subprotocol.size() > 128)
                return std::unexpected(err(std::errc::message_size));
            if (!request.subprotocol.empty() && !token(request.subprotocol))
                return std::unexpected(make_error_code(Errc::invalid_header));
            std::size_t bytes = 0;
            std::vector<std::string> names;
            names.reserve(request.headers.size());
            for (const auto& h : request.headers)
            {
                if (h.name.size() > 256 || h.value.size() > 4096)
                    return std::unexpected(err(std::errc::message_size));
                bytes += h.name.size() + h.value.size() + 4;
                if (bytes > 8192) return std::unexpected(err(std::errc::message_size));
                if (!token(h.name)) return std::unexpected(make_error_code(Errc::invalid_header));
                for (const unsigned char c : h.value)
                    if (c < 0x20U || c == 0x7fU)
                        return std::unexpected(make_error_code(Errc::invalid_header));
                const auto name = lower(h.name);
                constexpr std::array<std::string_view, 11> forbidden{
                    "host", "connection", "upgrade", "content-length", "transfer-encoding",
                    "expect", "trailer", "te", "keep-alive", "proxy-authorization", "proxy-connection"};
                if (name.starts_with("sec-websocket-") || std::ranges::find(forbidden, name) != forbidden.end() ||
                    std::ranges::find(names, name) != names.end())
                    return std::unexpected(make_error_code(Errc::invalid_header));
                names.push_back(name);
            }
            return {};
        }

        bool valid_options(const Options& o) noexcept
        {
            constexpr std::size_t mib = 1024 * 1024;
            // Ограничиваем логический максимум памяти всего Client. Beast
            // и OpenSSL имеют дополнительные внутренние буферы; это не RSS cap.
            if (!o.max_connections || o.max_connections > 256 || !o.max_dns || o.max_dns > 1024 ||
                !o.max_message_bytes || o.max_message_bytes > 16 * mib || !o.max_queue_bytes ||
                o.max_queue_bytes > 32 * mib || !o.max_queue_messages || o.max_queue_messages > 4096)
                return false;
            // Beast 1.83/1.90 использует HTTP parser с response body_limit
            // 8 MiB при upgrade. Учитываем и этот временный буфер.
            const auto per_connection = 2 * o.max_message_bytes + o.max_queue_bytes + 8 * mib;
            const auto duration_ok = [](auto d) { return d >= 1ms && d <= 24h; };
            return o.max_connections <= (1024 * mib) / per_connection &&
                duration_ok(o.connect_timeout) && duration_ok(o.idle_timeout) &&
                duration_ok(o.close_timeout) && duration_ok(o.stable_after) && o.max_reconnects <= 1000 &&
                o.backoff.initial >= 1ms;
        }
    }

    namespace detail
    {
        struct State;

        // Context разделяет неизменяемые настройки, DNS admission, TLS store
        // и один strand. Strand сериализует исполнение даже при нескольких
        // потоках io_context::run(). Для масштабирования можно иметь несколько
        // Client; ни один WebSocket не создаёт собственный рабочий поток.
        struct Context final
        {
            Context(asio::strand<asio::any_io_executor> ex, Options config,
                net::DnsResolver dns, std::unique_ptr<asio::ssl::context> ssl, net::Backoff delay)
                : strand(std::move(ex)), options(std::move(config)), resolver(std::move(dns)),
                  tls(std::move(ssl)), backoff(delay), slots(options.max_connections) {}

            const asio::strand<asio::any_io_executor> strand;
            const Options options;
            const net::DnsResolver resolver;
            const std::unique_ptr<asio::ssl::context> tls;
            const net::Backoff backoff;
            std::mutex mutex;
            bool shutdown = false;
            // Слабые ссылки исключают цикл Context -> State -> Context.
            // Слот удерживается до уничтожения State, включая поздние I/O.
            std::vector<std::weak_ptr<State>> slots;
        };

        // Callback отмены отдельного сообщения только будит owner strand.
        // В отличие от Stop он не закрывает соединение сам.
        struct WakeOnStop final
        {
            std::weak_ptr<State> state;
            void operator()() const noexcept;
        };

        struct Outgoing final
        {
            Outgoing(Message value, net::Deadline until, Connection::SendHandler handler, std::stop_token stop_token)
                : message(std::move(value)), deadline(until), completion(std::move(handler)),
                  bytes(message.data.size()), stop(stop_token) {}
            Message message;
            net::Deadline deadline;
            Connection::SendHandler completion;
            const std::size_t bytes;
            const std::stop_token stop;
            std::optional<std::stop_callback<WakeOnStop>> registration;
        };

        struct Stop final
        {
            std::weak_ptr<State> state;
            void operator()() const noexcept;
        };

        struct State final : std::enable_shared_from_this<State>
        {
            State(std::shared_ptr<Context> ctx, Request req, net::Url parsed, Handlers callbacks,
                std::stop_token token_value, net::Deadline first)
                : context(std::move(ctx)), request(std::move(req)), url(std::move(parsed)),
                  handlers(std::move(callbacks)), token(token_value), initial_deadline(first),
                  stage_timer(context->strand), send_timer(context->strand), rng(std::random_device{}()) {}

            const std::shared_ptr<Context> context;
            const Request request;
            const net::Url url;
            Handlers handlers;
            const std::stop_token token;
            const net::Deadline initial_deadline;
            std::optional<std::stop_callback<Stop>> registration;

            // Только admission и mailbox доступны producer threads. Все
            // остальные члены принадлежат strand. Mutex одновременно защищает
            // лимит count/bytes, generation и единственный ожидающий wake.
            std::mutex mutex;
            std::list<std::shared_ptr<Outgoing>> queue;
            std::size_t count = 0;
            std::size_t bytes = 0;
            Statistics stats;
            std::uint64_t accepting = 0;
            bool wake_pending = false;
            enum class StopMode { none, graceful, abort };
            StopMode stop_mode = StopMode::none;
            Clock::time_point close_deadline{};

            asio::steady_timer stage_timer;
            asio::steady_timer send_timer;
            std::optional<Clock::time_point> send_at;
            std::uint64_t timer_epoch = 0;
            std::uint64_t send_epoch = 0;
            std::mt19937_64 rng;
            std::stop_source dns_stop;
            std::optional<net::ResolvedEndpoint> resolved;
            std::unique_ptr<Transport> transport;
            std::shared_ptr<Outgoing> active;
            std::uint64_t generation = 0;
            std::uint32_t retries = 0;
            std::size_t pending = 0; // только DNS и transport completions
            Stage stage = Stage::none;
            bool opened = false;
            bool ending = false;
            bool terminal = false;
            bool closing = false;
            bool close_started = false;
            bool can_retry = false;
            bool event_failed = false;
            Clock::time_point open_since{};
            Clock::time_point connect_end{};
            bool attempt_started = false;
            std::error_code failure;
            std::uint16_t peer_code = 0;
            unsigned http_status = 0;

            // Все публичные функции, вызываемые из других потоков,
            // только меняют mailbox и post() одного wake. post, не dispatch,
            // гарантирует отсутствие синхронного callback под mutex.
            void wake_locked()
            {
                if (wake_pending) return;
                wake_pending = true;
                try
                {
                    asio::post(context->strand, [self = shared_from_this()]
                    {
                        { std::lock_guard lock(self->mutex); self->wake_pending = false; }
                        self->guard([&] { self->pump(); });
                    });
                }
                catch (...)
                {
                    wake_pending = false;
                    throw;
                }
            }

            Result<void> request_stop(StopMode mode) noexcept
            {
                try
                {
                    std::lock_guard lock(mutex);
                    if (stop_mode == StopMode::none) close_deadline = Clock::now() + context->options.close_timeout;
                    if (stop_mode != StopMode::abort) stop_mode = mode;
                    accepting = 0;
                    wake_locked();
                    return {};
                }
                catch (...) { return std::unexpected(exception_code()); }
            }

            static void increment(std::uint64_t& value, std::uint64_t delta = 1) noexcept
            {
                const auto max = std::numeric_limits<std::uint64_t>::max();
                value += std::min(delta, max - value);
            }

            Statistics snapshot()
            {
                std::lock_guard lock(mutex);
                auto result = stats;
                result.queued = count;
                result.queued_bytes = bytes;
                return result;
            }

            void callback_error() noexcept
            {
                std::lock_guard lock(mutex);
                increment(stats.callback_errors);
            }

            Result<void> reject(std::error_code ec)
            {
                std::lock_guard lock(mutex);
                increment(stats.rejected);
                return std::unexpected(ec);
            }

            Result<void> submit(std::uint64_t gen, Message message, net::Deadline deadline,
                Connection::SendHandler completion, std::stop_token stop)
            {
                if (!completion || !gen) return reject(err(std::errc::invalid_argument));
                if (auto checked = net::check_operation(deadline, stop); !checked) return reject(checked.error());
                const auto size = message.data.size();
                const auto& o = context->options;
                if (size > o.max_message_bytes || size > o.max_queue_bytes)
                    return reject(err(std::errc::message_size));
                if (message.text && !utf8(message.data)) return reject(make_error_code(Errc::invalid_text));
                try
                {
                    // Регистрация stop_callback МОЖЕТ выполниться inline,
                    // если token отменён. Создаём её до mutex; временная
                    // память здесь относится к вызывающему producer, ещё
                    // не к принятой очереди. Повторно проверяем token и лимит
                    // под mutex непосредственно перед admission.
                    if (message.data.capacity() > size + 64) message.data = std::string(message.data);
                    auto item = std::make_shared<Outgoing>(std::move(message), deadline, std::move(completion), stop);
                    item->registration.emplace(stop, WakeOnStop{weak_from_this()});
                    std::lock_guard lock(mutex);
                    const auto rejected = [&](std::error_code ec) -> Result<void>
                    {
                        increment(stats.rejected);
                        return std::unexpected(ec);
                    };
                    if (stop_mode != StopMode::none || accepting != gen)
                        return rejected(make_error_code(Errc::not_open));
                    if (auto checked = net::check_operation(deadline, stop); !checked) return rejected(checked.error());
                    if (count >= o.max_queue_messages || size > o.max_queue_bytes - bytes)
                        return rejected(err(std::errc::no_buffer_space));
                    queue.push_back(item);
                    try { wake_locked(); }
                    catch (...) { queue.pop_back(); throw; }
                    ++count;
                    bytes += size;
                    increment(stats.accepted);
                    return {};
                }
                catch (...) { return reject(exception_code()); }
            }

            // Получаем снимок stop-флага под mutex. При неудачном post()
            // флаг остаётся установлен: следующий I/O или таймер его увидит.
            StopMode mode()
            {
                std::lock_guard lock(mutex);
                return stop_mode;
            }

            void no_admission()
            {
                std::lock_guard lock(mutex);
                accepting = 0;
            }

            bool notify(Event event) noexcept
            {
                {
                    std::lock_guard lock(mutex);
                    stats.status = event.status;
                    stats.generation = event.generation;
                    if (event.status == Status::connecting && event.generation > 1) increment(stats.reconnects);
                }
                if (event_failed) return false;
                try { handlers.event(std::move(event)); return true; }
                catch (...) { event_failed = true; callback_error(); return false; }
            }

            // Исключения из нашего кода и callbacks не выходят в io_context.
            // Все ожидающие записи получают результат; повторов не происходит.
            template<class F> void guard(F&& fn) noexcept
            {
                try { fn(); }
                catch (...) { end(exception_code(), false); }
            }

            void complete(std::shared_ptr<Outgoing> item, std::error_code ec, Delivery delivery) noexcept
            {
                // Буфер больше не используется Asio. Освобождаем его до
                // возврата admission, чтобы reentrant send не удваивал бюджет.
                item->registration.reset();
                std::string{}.swap(item->message.data);
                {
                    std::lock_guard lock(mutex);
                    --count;
                    bytes -= item->bytes;
                    increment(stats.completed);
                    if (delivery == Delivery::written) increment(stats.written);
                    else increment(stats.failed);
                }
                try { item->completion(SendResult{ec, delivery}); }
                catch (...)
                {
                    callback_error();
                    can_retry = false;
                    if (!ending) { stage = Stage::callback; end(make_error_code(Errc::callback_failed), false); }
                }
            }

            void reject_queue(std::error_code ec) noexcept
            {
                std::list<std::shared_ptr<Outgoing>> removed;
                { std::lock_guard lock(mutex); removed.splice(removed.end(), queue); }
                for (auto& item : removed) complete(std::move(item), ec, Delivery::not_sent);
            }

            void cancel_stage() noexcept
            {
                // Сначала логически инвалидируем старый handler: он мог
                // уже находиться в очереди executor до вызова cancel().
                ++timer_epoch;
                try
                {
                    // Актуальный API Boost.Asio: cancel() без error_code.
                    static_cast<void>(stage_timer.cancel());
                }
                catch (...)
                {
                    // Cleanup должен оставаться noexcept. Даже если отмена
                    // не удалась, старый handler проверит epoch и не изменит
                    // состояние соединения при последующем выполнении.
                }
            }

            void cancel_send() noexcept
            {
                // Инвалидируем предыдущий таймер отправки и его deadline.
                ++send_epoch;
                send_at.reset();
                try
                {
                    static_cast<void>(send_timer.cancel());
                }
                catch (...)
                {
                    // Аналогично cancel_stage(): send_epoch защищает от
                    // запоздалого handler; исключение не покидает cleanup.
                }
            }

            template<class F> void arm_stage(Clock::time_point when, F fn)
            {
                cancel_stage();
                const auto epoch = timer_epoch;
                stage_timer.expires_at(when);
                stage_timer.async_wait([self = shared_from_this(), epoch, fn = std::move(fn)](Error ec)
                {
                    if (epoch != self->timer_epoch || ec == asio::error::operation_aborted || self->terminal) return;
                    self->guard([&]
                    {
                        if (ec) self->end(static_cast<std::error_code>(ec), false);
                        else fn(*self);
                    });
                });
            }

            void arm_send(std::optional<Clock::time_point> when)
            {
                if (when == send_at) return;
                cancel_send();
                if (!when) return;
                send_at = when;
                const auto epoch = send_epoch;
                send_timer.expires_at(*when);
                send_timer.async_wait([self = shared_from_this(), epoch](Error ec)
                {
                    if (epoch != self->send_epoch || ec == asio::error::operation_aborted || self->terminal) return;
                    self->send_at.reset();
                    self->guard([&]
                    {
                        if (ec) self->end(static_cast<std::error_code>(ec), false);
                        else self->pump();
                    });
                });
            }

            // pending удерживает Transport до возврата всех его completion
            // handlers. Обёртка единообразно обрабатывает исключение при
            // initiation (операция не была запущена) и при completion.
            template<class Start, class Finish> void launch(Start&& start, Finish finish)
            {
                ++pending;
                try
                {
                    start([self = shared_from_this(), finish = std::move(finish)](auto... args) mutable
                    {
                        // Transport callback всё ещё на стеке. Оставляем
                        // pending занятым до окончания finish; после вызова
                        // done транспортный handler больше не использует stream.
                        self->guard([&] { finish(*self, std::move(args)...); });
                        --self->pending;
                        self->settle_if_drained();
                    });
                }
                catch (...)
                {
                    --pending;
                    throw;
                }
            }

            void settle_if_drained() noexcept
            {
                // Asio разрешает уничтожение I/O объекта внутри его
                // completion; наша обёртка Transport после вызова done()
                // тоже не обращается к this. Поэтому дополнительный post
                // не нужен: последняя операция уже вернула буфер.
                if (ending && pending == 0) settle();
            }

            void start()
            {
                registration.emplace(token, Stop{weak_from_this()});
                if (mode() != StopMode::none || token.stop_requested())
                    return end(err(std::errc::operation_canceled), false);
                attempt();
            }

            void attempt()
            {
                if (mode() != StopMode::none || token.stop_requested())
                    return end(err(std::errc::operation_canceled), false);
                if (generation == std::numeric_limits<std::uint64_t>::max())
                    return end(err(std::errc::value_too_large), false);
                ++generation;
                attempt_started = true;
                stage = context->options.local ? Stage::local : Stage::dns;
                dns_stop = std::stop_source{};
                peer_code = 0;
                http_status = 0;
                const auto deadline = generation == 1 ? Result<net::Deadline>(initial_deadline) :
                    net::Deadline::after(context->options.connect_timeout);
                if (!deadline) return end(deadline.error(), false);
                connect_end = deadline->time_point();
                if (!notify({Status::connecting, generation, stage, {}, 0, false, 0ms}))
                    return end(make_error_code(Errc::callback_failed), false);
                if (!check_connect()) return;
                arm_stage(deadline->time_point(), [](State& s) { static_cast<void>(s.check_connect()); });
                if (context->options.local)
                {
                    transport = make_local(context->strand, context->options.max_message_bytes);
                    launch([&](Done done) { transport->connect_local(*context->options.local, std::move(done)); },
                        [](State& s, Error ec)
                        {
                            if (s.ending || !s.check_connect()) return;
                            if (ec) return s.end(transport_error(ec), true);
                            if (auto checked = s.transport->check_local(*s.context->options.local); !checked)
                                return s.end(checked.error(), false);
                            s.upgrade();
                        });
                    return;
                }
                ++pending;
                Result<void> accepted;
                try
                {
                    // Resolver создан на том же strand; внутренний strand
                    // DNS вложен в него. Callback сериализован с State.
                    accepted = context->resolver.async_resolve(url, request.policy, *deadline,
                        dns_stop.get_token(), [self = shared_from_this()](Result<net::ResolvedEndpoint> result)
                        {
                            self->guard([&]
                            {
                                if (self->ending || !self->check_connect()) return;
                                if (!result)
                                {
                                    const auto ec = result.error();
                                    const bool retry = ec.category() != net::make_error_code(net::Errc::invalid_url).category();
                                    self->end(ec, retry);
                                }
                                else self->on_dns(std::move(*result));
                            });
                            --self->pending;
                            self->settle_if_drained();
                        });
                }
                catch (...) { --pending; throw; }
                if (!accepted) { --pending; end(accepted.error(), true); }
            }

            // Проверяем абсолютный дедлайн также при completion. Иначе
            // уже готовый socket handler мог бы обогнать timer handler.
            bool check_connect()
            {
                if (mode() != StopMode::none || token.stop_requested())
                {
                    end(err(std::errc::operation_canceled), false);
                    return false;
                }
                if (Clock::now() >= connect_end)
                {
                    end(err(std::errc::timed_out), true);
                    return false;
                }
                return true;
            }

            void on_dns(net::ResolvedEndpoint result)
            {
                if (!check_connect()) return;
                resolved.emplace(std::move(result));
                stage = Stage::tcp;
                transport = url.secure() ? make_tls(context->strand, *context->tls, context->options.max_message_bytes)
                    : make_plain(context->strand, context->options.max_message_bytes);
                launch([&](Done done) { transport->connect(*resolved, std::move(done)); },
                    [](State& s, Error ec)
                    {
                        if (s.ending || !s.check_connect()) return;
                        if (ec) return s.end(transport_error(ec), true);
                        if (auto checked = s.transport->check_peer(*s.resolved); !checked) return s.end(checked.error(), false);
                        if (s.mode() != StopMode::none) return s.end(err(std::errc::operation_canceled), false);
                        if (s.url.secure()) s.begin_tls();
                        else s.upgrade();
                    });
            }

            void begin_tls()
            {
                stage = Stage::tls;
                if (auto result = transport->configure_tls(url); !result) return end(result.error(), false);
                launch([&](Done done) { transport->tls_handshake(std::move(done)); },
                    [](State& s, Error ec)
                    {
                        if (s.ending || !s.check_connect()) return;
                        // TLS failure не повторяем вслепую: это может быть
                        // ошибка проверки сертификата или identity.
                        if (ec) return s.end(transport_error(ec), false);
                        if (auto result = s.transport->check_tls(); !result) return s.end(result.error(), false);
                        s.upgrade();
                    });
            }

            void upgrade()
            {
                if (!check_connect()) return;
                stage = Stage::upgrade;
                launch([&](Done done) { transport->upgrade(url, request, context->options, std::move(done)); },
                    [](State& s, Error ec)
                    {
                        if (s.ending || !s.check_connect()) return;
                        // Redirects и повтор HTTP upgrade после отказа сервера
                        // не выполняются автоматически. Beast проверяет 101.
                        s.http_status = s.transport->upgrade_status();
                        if (ec) return s.end(transport_error(ec), false);
                        if (auto checked = s.transport->validate_upgrade(s.request.subprotocol); !checked)
                            return s.end(checked.error(), false);
                        s.on_open();
                    });
            }

            void on_open()
            {
                if (!check_connect()) return;
                cancel_stage();
                opened = true;
                open_since = Clock::now();
                stage = Stage::read;
                {
                    std::lock_guard lock(mutex);
                    if (stop_mode == StopMode::none) accepting = generation;
                }
                if (!notify({Status::open, generation, Stage::none, {}, 0, false, 0ms, http_status}))
                    return end(make_error_code(Errc::callback_failed), false);
                read();
                pump();
            }

            void read()
            {
                // Постоянно одна read-операция. Beast обрабатывает ping,
                // pong, fragmentation и close внутри неё; пользовательские
                // callbacks получают только полностью собранные сообщения.
                launch([&](ReadDone done) { transport->read(std::move(done)); },
                    [](State& s, Error ec, Message message)
                    {
                        if (s.ending) return;
                        if (ec)
                        {
                            s.peer_code = s.transport->close_code();
                            if (s.close_started && (ec == ws::error::closed || ec == asio::error::operation_aborted)) return;
                            if (ec == ws::error::closed)
                            {
                                const bool retry = s.peer_code == 1001 || s.peer_code == 1011 ||
                                    s.peer_code == 1012 || s.peer_code == 1013;
                                s.stage = Stage::read;
                                return s.end(s.closing ? std::error_code{} : make_error_code(Errc::peer_closed), retry);
                            }
                            s.stage = Stage::read;
                            const bool retry = ec != ws::condition::protocol_violation && ec != ws::error::message_too_big;
                            return s.end(transport_error(ec), retry);
                        }
                        if (s.mode() == StopMode::none && !s.closing)
                        {
                            {
                                std::lock_guard lock(s.mutex);
                                increment(s.stats.received);
                                increment(s.stats.received_bytes, static_cast<std::uint64_t>(message.data.size()));
                            }
                            try { s.handlers.message(s.generation, std::move(message)); }
                            catch (...) { s.callback_error(); s.stage = Stage::callback; return s.end(make_error_code(Errc::callback_failed), false); }
                        }
                        s.pump();
                        if (!s.ending && !s.close_started) s.read();
                    });
            }

            void pump()
            {
                if (terminal || ending) return;
                const auto stop = mode();
                if (stop == StopMode::abort) return end(err(std::errc::operation_canceled), false);
                if (active)
                {
                    if (auto checked = net::check_operation(active->deadline, active->stop); !checked)
                    {
                        stage = Stage::write;
                        return end(checked.error(), stop == StopMode::none);
                    }
                }
                if (stop == StopMode::graceful)
                {
                    if (!opened) return end(err(std::errc::operation_canceled), false);
                    if (!closing)
                    {
                        closing = true;
                        stage = Stage::close;
                        Clock::time_point when;
                        { std::lock_guard lock(mutex); when = close_deadline; }
                        arm_stage(when, [](State& s) { s.end(err(std::errc::timed_out), false); });
                        reject_queue(err(std::errc::operation_canceled));
                    }
                    if (!ending && !active && !close_started)
                    {
                        close_started = true;
                        cancel_send();
                        launch([&](Done done) { transport->close(std::move(done)); },
                            [](State& s, Error ec)
                            {
                                if (s.ending) return;
                                s.peer_code = s.transport->close_code();
                                s.end(transport_error(ec), false);
                            });
                    }
                    return;
                }
                if (!opened) return;
                std::list<std::shared_ptr<Outgoing>> expired;
                std::optional<Clock::time_point> earliest;
                {
                    std::lock_guard lock(mutex);
                    const auto now = Clock::now();
                    for (auto it = queue.begin(); it != queue.end();)
                    {
                        auto current = it++;
                        const auto when = (*current)->deadline.time_point();
                        if ((*current)->stop.stop_requested() || when <= now) expired.splice(expired.end(), queue, current);
                        else if (!earliest || when < *earliest) earliest = when;
                    }
                }
                for (auto& item : expired)
                {
                    const auto ec = item->stop.stop_requested() ? err(std::errc::operation_canceled) : err(std::errc::timed_out);
                    complete(std::move(item), ec, Delivery::not_sent);
                }
                if (ending || mode() != StopMode::none) return;
                if (!active)
                {
                    std::lock_guard lock(mutex);
                    if (!queue.empty() && stop_mode == StopMode::none)
                    {
                        active = std::move(queue.front());
                        queue.pop_front();
                    }
                }
                if (active && !writing)
                {
                    if (auto checked = net::check_operation(active->deadline, active->stop); !checked)
                    {
                        complete(std::exchange(active, {}), checked.error(), Delivery::not_sent);
                        // Уже запланированный wake либо timer вызовет pump.
                        std::lock_guard lock(mutex);
                        wake_locked();
                        return;
                    }
                    writing = true;
                    try
                    {
                        launch([&](Done done) { transport->write(active->message, std::move(done)); },
                            [](State& s, Error ec)
                            {
                                s.writing = false;
                                auto item = std::exchange(s.active, {});
                                if (ec || s.ending)
                                {
                                    const auto error = s.ending && s.failure ? s.failure :
                                        (ec ? transport_error(ec) : err(std::errc::operation_canceled));
                                    if (!s.ending) { s.stage = Stage::write; s.end(error, true); }
                                    s.complete(std::move(item), error, Delivery::possibly_sent);
                                }
                                else if (auto checked = net::check_operation(item->deadline, item->stop); !checked)
                                {
                                    s.stage = Stage::write;
                                    s.end(checked.error(), true);
                                    s.complete(std::move(item), checked.error(), Delivery::possibly_sent);
                                }
                                else s.complete(std::move(item), {}, Delivery::written);
                                s.pump();
                            });
                    }
                    catch (...)
                    {
                        writing = false;
                        auto ec = exception_code();
                        auto item = std::exchange(active, {});
                        stage = Stage::write;
                        end(ec, false);
                        complete(std::move(item), ec, Delivery::possibly_sent);
                    }
                }
                if (ending) return;
                if (active && (!earliest || active->deadline.time_point() < *earliest)) earliest = active->deadline.time_point();
                arm_send(earliest);
            }
            bool writing = false;

            void end(std::error_code ec, bool retry) noexcept
            {
                if (terminal || ending) return;
                ending = true;
                can_retry = retry;
                failure = ec;
                no_admission();
                cancel_stage();
                cancel_send();
                dns_stop.request_stop();
                if (transport) transport->abort();
                reject_queue(ec ? ec : err(std::errc::operation_canceled));
                if (!pending) settle();
            }

            void settle() noexcept
            {
                if (terminal || !ending || pending) return;
                // Ни один transport handler больше не обращается к buffer,
                // socket, SSL или request. Только теперь уничтожаем их.
                transport.reset();
                resolved.reset();
                if (active) complete(std::exchange(active, {}),
                    failure ? failure : err(std::errc::operation_canceled), Delivery::possibly_sent);
                if (opened && Clock::now() - open_since >= context->options.stable_after) retries = 0;
                opened = false;
                closing = false;
                close_started = false;
                const bool retry = attempt_started && can_retry && !event_failed && mode() == StopMode::none &&
                    !token.stop_requested() && retries < context->options.max_reconnects;
                auto delay = 0ms;
                if (retry) delay = std::max(1ms, context->backoff.delay(retries++, rng));
                const bool notified = !attempt_started || notify({Status::disconnected, generation, stage, failure, peer_code, retry, delay, http_status});
                attempt_started = false;
                if (retry && notified)
                {
                    // notify() вызывает пользовательский callback. Пока он
                    // выполняется, другой поток или сам callback может
                    // вызвать abort(), close(), shutdown() или request_stop().
                    // disconnected уже описал ошибку старого транспорта;
                    // stopped должен сообщить причину отмены реконнекта.
                    if (mode() != StopMode::none || token.stop_requested())
                    {
                        failure = err(std::errc::operation_canceled);
                    }
                    else
                    {
                        // Если stop поступит после этой проверки, mailbox
                        // wake обработает его на том же strand уже после
                        // выхода из settle(). attempt() тоже проверяет stop.
                        ending = false;
                        try { arm_stage(Clock::now() + delay, [](State& s) { s.attempt(); }); return; }
                        catch (...) { ending = true; failure = exception_code(); }
                    }
                }
                if (!notified) failure = make_error_code(Errc::callback_failed);
                terminal = true;
                cancel_stage();
                cancel_send();
                registration.reset();
                static_cast<void>(notify({Status::stopped, generation, stage, failure, peer_code, false, 0ms, http_status}));
                // Освобождаем callback captures после терминального события.
                // Не держим пользовательские объекты до уничтожения handle.
                handlers = {};
            }
        };

        void WakeOnStop::operator()() const noexcept
        {
            if (auto self = state.lock())
            {
                try { std::lock_guard lock(self->mutex); self->wake_locked(); }
                catch (...) { /* stop_token остаётся отменённым; deadline — fallback. */ }
            }
        }

        void Stop::operator()() const noexcept
        {
            // std::stop_callback запускается синхронно на произвольном
            // потоке. Он никогда напрямую не трогает socket или SSL.
            if (auto self = state.lock()) static_cast<void>(self->request_stop(State::StopMode::abort));
        }
    }

    Connection::Connection(std::shared_ptr<detail::State> state) noexcept : state_(std::move(state)) {}
    Connection::~Connection() { if (state_) static_cast<void>(abort()); }
    Result<void> Connection::send(std::uint64_t generation, Message message, net::Deadline deadline, SendHandler completion, std::stop_token stop)
    {
        return state_->submit(generation, std::move(message), deadline, std::move(completion), stop);
    }
    Statistics Connection::statistics() const { return state_->snapshot(); }
    Result<void> Connection::close() noexcept { return state_->request_stop(detail::State::StopMode::graceful); }
    Result<void> Connection::abort() noexcept { return state_->request_stop(detail::State::StopMode::abort); }

    Client::Client(std::shared_ptr<detail::Context> context) noexcept : context_(std::move(context)) {}
    Client::~Client() { shutdown(); }

    Result<std::unique_ptr<Client>> Client::create(asio::any_io_executor executor, Options options)
    {
        if (!executor || !valid_options(options) ||
            (options.local && (!net::valid_unix_path(options.local->path) || options.tls.identity)))
            return std::unexpected(err(std::errc::invalid_argument));
        try
        {
            auto backoff = net::Backoff::create(options.backoff);
            if (!backoff) return std::unexpected(backoff.error());
            auto strand = asio::make_strand(std::move(executor));
            auto resolver = net::DnsResolver::create(strand, options.max_dns);
            if (!resolver) return std::unexpected(resolver.error());
            auto tls = net::create_client_tls_context(options.tls);
            if (!tls) return std::unexpected(tls.error());
            // Не допускаем возобновление TLS с состоянием прежней сессии.
            SSL_CTX_set_session_cache_mode((*tls)->native_handle(), SSL_SESS_CACHE_OFF);
            auto context = std::make_shared<detail::Context>(std::move(strand), std::move(options),
                std::move(*resolver), std::move(*tls), *backoff);
            return std::unique_ptr<Client>(new Client(std::move(context)));
        }
        catch (...) { return std::unexpected(exception_code()); }
    }

    Result<std::unique_ptr<Connection>> Client::connect(Request request, Handlers handlers, std::stop_token stop)
    {
        if (!handlers.event || !handlers.message) return std::unexpected(err(std::errc::invalid_argument));
        if (stop.stop_requested()) return std::unexpected(err(std::errc::operation_canceled));
        try
        {
            auto initial_deadline = net::Deadline::after(context_->options.connect_timeout);
            if (!initial_deadline) return std::unexpected(initial_deadline.error());
            auto parsed = net::parse_url(request.url);
            if (!parsed) return std::unexpected(parsed.error());
            if (parsed->scheme() != net::Scheme::ws && parsed->scheme() != net::Scheme::wss)
                return std::unexpected(net::make_error_code(net::Errc::unsupported_scheme));
            if (context_->options.local)
            {
                if (auto checked = net::check_unix_url(*parsed, net::Scheme::ws); !checked) return std::unexpected(checked.error());
            }
            else
            {
                if (auto checked = request.policy.check_url(*parsed); !checked) return std::unexpected(checked.error());
                if (auto checked = net::check_tls_origin(context_->options.tls, *parsed); !checked) return std::unexpected(checked.error());
            }
            if (auto checked = validate_request(request); !checked) return std::unexpected(checked.error());
            // В plaintext профиле не принимаем дополнительные заголовки:
            // неизвестное имя может тоже содержать API key, не только Authorization.
            if (!context_->options.local && !parsed->secure() && !request.headers.empty()) return std::unexpected(make_error_code(Errc::invalid_header));
            // Храним только канонический URL в State. Сжимаем резерв памяти
            // caller-owned строк/вектора перед долгоживущим хранением.
            std::string{}.swap(request.url);
            std::vector<Header> compact;
            compact.reserve(request.headers.size());
            for (const auto& h : request.headers) compact.push_back({std::string(h.name), std::string(h.value)});
            request.headers = std::move(compact);
            request.subprotocol = std::string(request.subprotocol);
            auto state = std::make_shared<detail::State>(context_, std::move(request), std::move(*parsed), std::move(handlers), stop, *initial_deadline);
            // Пока admission не завершён, handle пуст. При отказе никакой
            // abort/callback не запускается. Пользовательские captures
            // уничтожаются после снятия Context mutex, а не под ним.
            auto handle = std::unique_ptr<Connection>(new Connection(std::shared_ptr<detail::State>{}));
            {
                std::lock_guard lock(context_->mutex);
                if (context_->shutdown || stop.stop_requested()) return std::unexpected(err(std::errc::operation_canceled));
                auto slot = std::ranges::find_if(context_->slots, [](const auto& item) { return item.expired(); });
                if (slot == context_->slots.end()) return std::unexpected(err(std::errc::no_buffer_space));
                asio::post(context_->strand, [state] { state->guard([&] { state->start(); }); });
                *slot = state;
                handle->state_ = state;
            }
            return handle;
        }
        catch (...) { return std::unexpected(exception_code()); }
    }

    void Client::shutdown() noexcept
    {
        // Фиксированный массив: shutdown не требует выделения памяти
        // для снимка. Не вызываем пользовательские destructors под lock.
        std::array<std::shared_ptr<detail::State>, 256> snapshot;
        {
            std::lock_guard lock(context_->mutex);
            if (context_->shutdown) return;
            context_->shutdown = true;
            for (std::size_t i = 0; i < context_->slots.size(); ++i) snapshot[i] = context_->slots[i].lock();
        }
        for (const auto& state : snapshot)
            if (state) static_cast<void>(state->request_stop(detail::State::StopMode::abort));
    }
}
