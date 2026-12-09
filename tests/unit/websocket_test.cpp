#include <qxs/websocket/client.hpp>
#include <qxs/net/error.hpp>
#include "http_dns_fixture.hpp"

#include <boost/asio/io_context.hpp>
#include <boost/asio/executor_work_guard.hpp>

#include <array>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <future>
#include <iostream>
#include <mutex>
#include <stdexcept>
#include <string_view>
#include <thread>

namespace
{
    namespace ws = qxs::websocket;
    namespace net = qxs::net;
    namespace asio = boost::asio;
    using namespace std::chrono_literals;

    void check(bool result, std::string_view message)
    {
        // В отличие от assert, эта проверка работает и при NDEBUG.
        if (!result) throw std::runtime_error(std::string(message));
    }

    template<class T> T take(qxs::Result<T> result)
    {
        if (!result) throw std::system_error(result.error());
        return std::move(*result);
    }

    void ok(qxs::Result<void> result)
    {
        if (!result) throw std::system_error(result.error());
    }

    template<class T> T wait(std::future<T> future)
    {
        check(future.wait_for(8s) == std::future_status::ready, "completion timeout");
        return future.get();
    }

    // Два run() потока проверяют, что strand, а не случайная
    // однопоточность теста, сериализует сетевые обработчики.
    // В destructor сначала убираем work guard, затем join. io.stop()
    // намеренно не используется: нужен реальный drain отменённых I/O.
    struct Runtime
    {
        asio::io_context io;
        asio::executor_work_guard<asio::io_context::executor_type> work{io.get_executor()};
        std::jthread a{[this] { io.run(); }};
        std::jthread b{[this] { io.run(); }};
        ~Runtime() { work.reset(); }
    };

    struct Inbox
    {
        std::mutex mutex;
        std::condition_variable cv;
        std::deque<ws::Event> events;
        std::deque<std::pair<std::uint64_t, ws::Message>> messages;
        bool overlap = false;
        std::atomic_flag executing = ATOMIC_FLAG_INIT;

        struct Enter
        {
            Inbox& inbox;
            explicit Enter(Inbox& value) : inbox(value)
            {
                if (inbox.executing.test_and_set())
                {
                    std::lock_guard lock(inbox.mutex);
                    inbox.overlap = true;
                }
            }
            ~Enter() { inbox.executing.clear(); }
        };

        // Дополнительный event hook позволяет сделать контролируемый
        // барьер в тесте admission/expiry; production callbacks не ждут.
        static ws::Handlers handlers(std::shared_ptr<Inbox> self,
            std::function<void(ws::Event)> hook = {})
        {
            return {
                [self, hook = std::move(hook)](ws::Event event)
                {
                    Enter enter(*self);
                    {
                        std::lock_guard lock(self->mutex);
                        self->events.push_back(event);
                    }
                    self->cv.notify_all();
                    if (hook) hook(event);
                },
                [self](std::uint64_t generation, ws::Message message)
                {
                    Enter enter(*self);
                    {
                        std::lock_guard lock(self->mutex);
                        self->messages.emplace_back(generation, std::move(message));
                    }
                    self->cv.notify_all();
                }
            };
        }

        ws::Event next(ws::Status status)
        {
            std::unique_lock lock(mutex);
            check(cv.wait_for(lock, 8s, [&] { return !events.empty(); }), "event timeout");
            auto event = events.front();
            events.pop_front();
            check(!overlap, "concurrent callbacks on one strand");
            if (event.status != status)
            {
                std::cerr << "unexpected state " << static_cast<int>(event.status)
                          << " stage " << static_cast<int>(event.stage)
                          << " error " << event.error.message() << '\n';
                throw std::runtime_error("unexpected state transition");
            }
            return event;
        }

        ws::Message message(std::uint64_t generation)
        {
            std::unique_lock lock(mutex);
            check(cv.wait_for(lock, 8s, [&] { return !messages.empty(); }), "message timeout");
            auto item = std::move(messages.front());
            messages.pop_front();
            check(item.first == generation, "wrong generation on message");
            return std::move(item.second);
        }
    };

    ws::Request request(const std::string& base, std::string_view path)
    {
        const std::array local{asio::ip::make_address("127.0.0.1"), asio::ip::make_address("::1")};
        return {base + std::string(path), take(net::EndpointPolicy::trusted_origin(take(net::parse_url(base)), local)), {}, {}};
    }

    struct Session
    {
        std::shared_ptr<Inbox> inbox;
        std::unique_ptr<ws::Connection> connection;

        std::uint64_t opened()
        {
            const auto begin = inbox->next(ws::Status::connecting);
            const auto open = inbox->next(ws::Status::open);
            check(begin.generation == open.generation && open.generation > 0, "open generation");
            return open.generation;
        }

        ws::Event stopped()
        {
            const auto disconnected = inbox->next(ws::Status::disconnected);
            check(!disconnected.will_reconnect, "unexpected reconnect");
            const auto end = inbox->next(ws::Status::stopped);
            check(end.generation == disconnected.generation, "terminal generation");
            return end;
        }

        void close()
        {
            ok(connection->close());
            const auto end = stopped();
            if (end.error) throw std::system_error(end.error, "graceful close");
        }
    };

    Session start(ws::Client& client, ws::Request r, std::stop_token token = {},
        std::function<void(ws::Event)> hook = {})
    {
        auto inbox = std::make_shared<Inbox>();
        auto handle = take(client.connect(std::move(r), Inbox::handlers(inbox, std::move(hook)), token));
        return {std::move(inbox), std::move(handle)};
    }

    std::future<ws::SendResult> send(ws::Connection& connection, std::uint64_t gen, ws::Message message,
        std::chrono::milliseconds timeout = 5s, std::stop_token token = {})
    {
        std::promise<ws::SendResult> promise;
        auto future = promise.get_future();
        ok(connection.send(gen, std::move(message), take(net::Deadline::after(timeout)),
            [p = std::move(promise)](auto result) mutable { p.set_value(result); }, token));
        return future;
    }

    void written(ws::SendResult result)
    {
        check(!result.error && result.delivery == ws::Delivery::written, "write not completed");
    }

    void rejected(ws::Connection& connection, std::uint64_t gen, ws::Message message,
        std::error_code expected, std::chrono::milliseconds timeout = 5s)
    {
        auto result = connection.send(gen, std::move(message), take(net::Deadline::after(timeout)),
            [](auto) { std::terminate(); });
        check(!result && result.error() == expected, "wrong send admission result");
    }

    ws::Options options()
    {
        ws::Options o;
        o.max_connections = 16;
        o.max_reconnects = 0;
        o.max_message_bytes = 1024;
        o.max_queue_bytes = 4096;
        o.max_queue_messages = 128;
        o.idle_timeout = 4s;
        o.connect_timeout = 3s;
        o.close_timeout = 2s;
        return o;
    }

    void admission(ws::Client& client, ws::Request r, std::error_code expected)
    {
        auto inbox = std::make_shared<Inbox>();
        auto result = client.connect(std::move(r), Inbox::handlers(inbox));
        check(!result && result.error() == expected, "wrong connect rejection");
    }

    void plain(const std::string& base)
    {
        Runtime runtime;
        auto client = take(ws::Client::create(runtime.io.get_executor(), options()));
        {
            auto session = start(*client, request(base, "/echo"));
            const auto gen = session.opened();
            for (auto message : std::array{ws::Message{"hello", true}, ws::Message{std::string("a\0b", 3), false}, ws::Message{"", true}, ws::Message{"\xd0\xb0", true}})
            {
                written(wait(send(*session.connection, gen, message)));
                auto echo = session.inbox->message(gen);
                check(echo.text == message.text && echo.data == message.data, "exact text/binary/empty message");
            }
            rejected(*session.connection, gen, {std::string(1025, 'x'), false}, std::make_error_code(std::errc::message_size));
            rejected(*session.connection, gen, {"\xc0\xaf", true}, ws::Errc::invalid_text);
            rejected(*session.connection, gen, {"\xed\xa0\x80", true}, ws::Errc::invalid_text);
            rejected(*session.connection, gen, {"\xf4\x90\x80\x80", true}, ws::Errc::invalid_text);
            rejected(*session.connection, gen, {"expired", true}, std::make_error_code(std::errc::timed_out), 0ms);
            rejected(*session.connection, gen + 1, {"wrong", true}, ws::Errc::not_open);

            // Четыре независимых producer threads. Каждый callback должен
            // выполниться один раз, а Beast никогда не получает две записи
            // одновременно. Полезная нагрузка мала, чтобы не превысить бюджет.
            auto completions = std::make_shared<std::atomic<unsigned>>(0);
            auto bad = std::make_shared<std::atomic<bool>>(false);
            std::array<std::jthread, 4> producers;
            for (unsigned index = 0; index < producers.size(); ++index)
                producers[index] = std::jthread([&, index]
                {
                    for (unsigned i = 0; i < 16; ++i)
                    {
                        auto r = session.connection->send(gen, {std::to_string(index) + ":" + std::to_string(i), true},
                            take(net::Deadline::after(5s)), [bad, completions](ws::SendResult result)
                            {
                                if (result.error || result.delivery != ws::Delivery::written) bad->store(true);
                                ++*completions;
                            });
                        if (!r) bad->store(true);
                    }
                });
            for (auto& producer : producers) producer.join();
            std::array<bool, 64> seen{};
            for (unsigned i = 0; i < seen.size(); ++i)
            {
                auto message = session.inbox->message(gen);
                const auto sep = message.data.find(':');
                check(sep != std::string::npos, "producer echo syntax");
                const auto a = std::stoul(message.data.substr(0, sep));
                const auto b = std::stoul(message.data.substr(sep + 1));
                check(a < 4 && b < 16 && !seen[a * 16 + b], "duplicate or corrupt producer message");
                seen[a * 16 + b] = true;
            }
            session.close();
            check(!bad->load() && completions->load() == 64, "producer completion count");
            const auto stats = session.connection->statistics();
            check(stats.accepted == 68 && stats.completed == 68 && stats.written == 68 &&
                  stats.queued == 0 && stats.queued_bytes == 0 && stats.received == 68 &&
                  stats.status == ws::Status::stopped, "consistent statistics");
            rejected(*session.connection, gen, {"closed", true}, ws::Errc::not_open);
        }
        {
            auto session = start(*client, request(base, "/fragment"));
            const auto gen = session.opened();
            check(session.inbox->message(gen).data == "hello", "fragment assembly");
            check(session.inbox->message(gen).data == "pong-seen", "automatic pong during fragmented read");
            session.close();
        }
        {
            auto session = start(*client, request(base, "/inspect?z=%2F&a=2&z=1"));
            const auto gen = session.opened();
            const auto parsed = take(net::parse_url(base));
            check(session.inbox->message(gen).data == "/inspect?z=%2F&a=2&z=1|" + parsed.authority() + "|none|", "exact target and Host");
            session.close();
        }
        for (const auto path : {"/large", "/invalid", "/peer-close"})
        {
            auto session = start(*client, request(base, path));
            static_cast<void>(session.opened());
            const auto end = session.stopped();
            check(static_cast<bool>(end.error), "invalid input/remote close must be observable");
            if (std::string_view(path) == "/peer-close")
                check(end.error == ws::Errc::peer_closed && end.peer_close_code == 1000, "peer close code");
        }
        for (const auto path : {"/redirect", "/reject", "/malformed", "/wrong-protocol", "/extension", "/oversized-header"})
        {
            auto r = request(base, path);
            r.subprotocol = "qxs-v1";
            auto session = start(*client, std::move(r));
            static_cast<void>(session.inbox->next(ws::Status::connecting));
            const auto end = session.stopped();
            check(end.stage == ws::Stage::upgrade && static_cast<bool>(end.error), "failed upgrade");
            if (std::string_view(path) == "/wrong-protocol") check(end.error == ws::Errc::subprotocol_mismatch, "subprotocol mismatch");
            if (std::string_view(path) == "/extension") check(end.error == ws::Errc::unsupported_extension, "unsolicited extension");
            if (std::string_view(path) == "/reject") check(end.http_status == 403, "HTTP status diagnostic");
            if (std::string_view(path) == "/redirect") check(end.http_status == 302, "redirect status diagnostic");
        }
        auto denied = request(base, "/must-not-send");
        denied.policy = net::EndpointPolicy::public_only(true);
        // Non-default port is rejected by public_only before network I/O.
        auto inbox = std::make_shared<Inbox>();
        check(!client->connect(std::move(denied), Inbox::handlers(inbox)), "public policy accepted local server");
        auto injection = request(base, "/must-not-send");
        injection.headers.push_back({"X-Test", "a\r\nb"});
        admission(*client, std::move(injection), ws::Errc::invalid_header);
        auto bad_protocol = request(base, "/must-not-send");
        bad_protocol.subprotocol = "a,b";
        admission(*client, std::move(bad_protocol), ws::Errc::invalid_header);

        {
            auto o = options();
            o.idle_timeout = 400ms;
            o.connect_timeout = 400ms;
            auto heartbeat = take(ws::Client::create(runtime.io.get_executor(), o));
            auto idle = start(*heartbeat, request(base, "/idle"));
            auto gen = idle.opened();
            check(idle.inbox->message(gen).data == "ping-seen", "idle ping");
            idle.close();
            auto silent = start(*heartbeat, request(base, "/silent"));
            static_cast<void>(silent.opened());
            check(silent.stopped().error == std::errc::timed_out, "idle timeout");
            auto upgrade = start(*heartbeat, request(base, "/stall-upgrade"));
            static_cast<void>(upgrade.inbox->next(ws::Status::connecting));
            check(upgrade.stopped().error == std::errc::timed_out, "absolute upgrade deadline");
        }
        {
            auto o = options();
            o.max_reconnects = 2;
            o.backoff = {20ms, 40ms, net::Jitter::none};
            auto reconnect = take(ws::Client::create(runtime.io.get_executor(), o));
            auto session = start(*reconnect, request(base, "/reconnect"));
            const auto first = session.opened();
            // Сервер получает команду и разрывает соединение. В зависимости
            // от гонки TCP write/read результат written или possibly_sent;
            // ни один из этих исходов не разрешает автоматический replay.
            const auto result = wait(send(*session.connection, first, {"once", true}));
            check(result.delivery != ws::Delivery::not_sent, "first command never sent");
            const auto lost = session.inbox->next(ws::Status::disconnected);
            check(lost.will_reconnect && lost.retry_after == 20ms, "reconnect schedule");
            const auto second = session.opened();
            check(second > first && session.inbox->message(second).data == "reconnected", "new generation");
            rejected(*session.connection, first, {"replay", true}, ws::Errc::not_open);
            written(wait(send(*session.connection, second, {"new", true})));
            check(session.inbox->message(second).data == "new", "new generation echo");
            session.close();
        }
        {
            auto o = options();
            o.max_connections = 2;
            o.max_queue_bytes = 12;
            o.max_queue_messages = 3;
            auto limited = take(ws::Client::create(runtime.io.get_executor(), o));
            auto gate = std::make_shared<std::promise<void>>();
            auto release = gate->get_future().share();
            // Намеренно задерживаем owner strand. Это не production pattern;
            // тест моделирует backlog без недетерминированной гонки со write.
            auto a = start(*limited, request(base, "/echo"), {}, [release](ws::Event e)
            {
                if (e.status == ws::Status::open && release.wait_for(5s) != std::future_status::ready)
                    throw std::runtime_error("gate timeout");
            });
            const auto gen = a.opened();
            auto expired = send(*a.connection, gen, {"1234", true}, 30ms);
            auto queued = send(*a.connection, gen, {"5678", true});
            std::stop_source cancel_message;
            auto canceled = send(*a.connection, gen, {"abcd", true}, 5s, cancel_message.get_token());
            cancel_message.request_stop();
            rejected(*a.connection, gen, {"9", true}, std::make_error_code(std::errc::no_buffer_space));
            // Дожидаемся истечения дедлайна по steady_clock, а не сетевого
            // события; запись всё ещё не может начаться из-за барьера.
            std::this_thread::sleep_for(60ms);
            gate->set_value();
            auto timeout = wait(std::move(expired));
            check(timeout.error == std::errc::timed_out && timeout.delivery == ws::Delivery::not_sent, "queue deadline");
            const auto cancellation = wait(std::move(canceled));
            check(cancellation.error == std::errc::operation_canceled && cancellation.delivery == ws::Delivery::not_sent, "queued send cancel");
            written(wait(std::move(queued)));
            check(a.inbox->message(gen).data == "5678", "expired write not delivered");
            std::stop_source stop;
            auto b = start(*limited, request(base, "/echo"), stop.get_token());
            static_cast<void>(b.opened());
            admission(*limited, request(base, "/must-not-send"), std::make_error_code(std::errc::no_buffer_space));
            stop.request_stop();
            check(b.stopped().error == std::errc::operation_canceled, "cancel one connection");
            written(wait(send(*a.connection, gen, {"still", true})));
            check(a.inbox->message(gen).data == "still", "other connection unaffected");
            limited->shutdown();
            check(a.stopped().error == std::errc::operation_canceled, "shutdown all");
            admission(*limited, request(base, "/must-not-send"), std::make_error_code(std::errc::operation_canceled));
        }
        {
            auto o = options();
            o.max_message_bytes = 16 * 1024 * 1024;
            o.max_queue_bytes = 17 * 1024 * 1024;
            auto limited = take(ws::Client::create(runtime.io.get_executor(), o));
            auto session = start(*limited, request(base, "/no-read"));
            const auto gen = session.opened();
            auto large = send(*session.connection, gen, {std::string(o.max_message_bytes, 'x'), false}, 500ms);
            auto queued = send(*session.connection, gen, {"never", true});
            const auto result = wait(std::move(large));
            check(result.error == std::errc::timed_out && result.delivery == ws::Delivery::possibly_sent,
                "active write deadline closes generation");
            check(wait(std::move(queued)).delivery == ws::Delivery::not_sent, "queued write canceled after active timeout");
            check(session.stopped().error == std::errc::timed_out, "terminal write timeout");
        }
        {
            // Проверяем как обычную конкурентную отмену, так и точное
            // окно между публикацией disconnected и установкой backoff.
            // В трёх последних сценариях callback удерживает strand,
            // пока основной поток не установит флаг остановки.
            enum class StopCase { concurrent_abort, during_abort, during_close, during_token };
            for (const auto kind : {StopCase::concurrent_abort, StopCase::during_abort,
                                   StopCase::during_close, StopCase::during_token})
            {
                auto o = options();
                o.max_reconnects = 2;
                o.backoff = {2s, 2s, net::Jitter::none};
                auto reconnect = take(ws::Client::create(runtime.io.get_executor(), o));
                std::stop_source source;
                std::promise<void> release;
                auto gate = release.get_future().share();
                auto session = start(*reconnect, request(base, "/drop-immediately"), source.get_token(),
                    [kind, gate](ws::Event event)
                    {
                        if (kind != StopCase::concurrent_abort && event.status == ws::Status::disconnected)
                        {
                            // Inbox уже опубликовал событие. Ограничиваем
                            // ожидание, чтобы ошибка теста не зависала вечно.
                            check(gate.wait_for(8s) == std::future_status::ready, "backoff callback gate timeout");
                        }
                    });
                static_cast<void>(session.opened());
                const auto disconnected = session.inbox->next(ws::Status::disconnected);
                check(disconnected.will_reconnect, "backoff scheduled");
                if (kind == StopCase::during_close) ok(session.connection->close());
                else if (kind == StopCase::during_token) check(source.request_stop(), "stop token requested");
                else ok(session.connection->abort());
                release.set_value();
                // Повторный disconnected или connecting здесь нарушил бы
                // контракт автомата. Причина stopped — именно отмена,
                // а не исходная ошибка транспорта из disconnected.
                const auto stopped = session.inbox->next(ws::Status::stopped);
                if (stopped.error != std::errc::operation_canceled)
                    throw std::system_error(stopped.error, "cancel backoff");
                check(stopped.generation == disconnected.generation && !stopped.will_reconnect,
                    "cancel backoff terminal generation");
            }
        }
        {
            auto inbox2 = std::make_shared<Inbox>();
            auto handlers = Inbox::handlers(inbox2);
            handlers.message = [](std::uint64_t, ws::Message) { throw std::runtime_error("test callback"); };
            Session session{inbox2, take(client->connect(request(base, "/inspect"), std::move(handlers)))};
            static_cast<void>(session.opened());
            check(session.stopped().error == ws::Errc::callback_failed, "callback exception isolation");
        }
    }

    void tls(const std::string& good, const std::string& wrong, const std::string& cn, const std::string& ca)
    {
        Runtime runtime;
        auto o = options();
        o.tls = {false, ca};
        auto client = take(ws::Client::create(runtime.io.get_executor(), o));
        auto dns = good;
        dns.replace(dns.find("127.0.0.1"), 9, "localhost");
        for (const auto& origin : {good, dns})
        {
            auto r = request(origin, "/inspect?z=%2F&a=2");
            r.subprotocol = "qxs-v1";
            r.headers.push_back({"X-Signed", "a=2,b=1"});
            auto session = start(*client, std::move(r));
            auto gen = session.opened();
            const auto url = take(net::parse_url(origin));
            const std::string sni = url.literal() ? "none" : "localhost";
            check(session.inbox->message(gen).data == "/inspect?z=%2F&a=2|" + url.authority() + "|" + sni + "|a=2,b=1", "TLS identity, SNI, Host, header");
            written(wait(send(*session.connection, gen, {"secure", true})));
            check(session.inbox->message(gen).data == "secure", "TLS data");
            session.close();
        }
        for (const auto& origin : {wrong, cn})
        {
            auto name = origin;
            name.replace(name.find("127.0.0.1"), 9, "localhost");
            auto session = start(*client, request(name, "/must-not-send"));
            static_cast<void>(session.inbox->next(ws::Status::connecting));
            auto end = session.stopped();
            check(end.stage == ws::Stage::tls && static_cast<bool>(end.error), "wrong SAN or CN-only accepted");
        }
        auto wrong_ip = start(*client, request(wrong, "/must-not-send"));
        static_cast<void>(wrong_ip.inbox->next(ws::Status::connecting));
        check(wrong_ip.stopped().stage == ws::Stage::tls, "wrong IP SAN accepted");
        auto untrusted = take(ws::Client::create(runtime.io.get_executor(), options()));
        auto no_ca = start(*untrusted, request(good, "/must-not-send"));
        static_cast<void>(no_ca.inbox->next(ws::Status::connecting));
        check(no_ca.stopped().stage == ws::Stage::tls, "untrusted CA accepted");
        auto host = request(dns, "/must-not-send");
        host.headers.push_back({"hOsT", "evil"});
        admission(*client, std::move(host), ws::Errc::invalid_header);
        auto dup = request(dns, "/must-not-send");
        dup.headers = {{"X-Test", "1"}, {"x-test", "2"}};
        admission(*client, std::move(dup), ws::Errc::invalid_header);
    }

    void dns_test(const std::string& base)
    {
        namespace fixture = qxs::test::dns;
        Runtime runtime;
        auto o = options();
        o.connect_timeout = 500ms;
        auto client = take(ws::Client::create(runtime.io.get_executor(), o));
        struct Release { ~Release() { fixture::release(); } } release;
        const auto origin = take(net::parse_url(base));
        const std::array a{asio::ip::make_address("127.0.0.1")};
        const std::array both{a.front(), asio::ip::make_address("127.0.0.2")};
        const auto narrow = take(net::EndpointPolicy::trusted_origin(origin, a));
        const auto broad = take(net::EndpointPolicy::trusted_origin(origin, both));
        for (auto answer : {fixture::Answer::first, fixture::Answer::second})
        {
            fixture::set(answer);
            auto session = start(*client, {base + "/who", broad, {}, {}});
            auto gen = session.opened();
            check(session.inbox->message(gen).data == (answer == fixture::Answer::first ? "127.0.0.1" : "127.0.0.2"), "fresh DNS address");
            session.close();
        }
        fixture::set(fixture::Answer::mixed);
        auto allowed = start(*client, {base + "/who", broad, {}, {}});
        auto denied = start(*client, {base + "/must-not-send", narrow, {}, {}});
        static_cast<void>(denied.inbox->next(ws::Status::connecting));
        check(denied.stopped().error == net::Errc::address_denied, "mixed DNS answer accepted");
        static_cast<void>(allowed.opened());
        allowed.close();
        fixture::set(fixture::Answer::blocked);
        std::stop_source stop;
        auto pending = start(*client, {base + "/must-not-send", broad, {}, {}}, stop.get_token());
        static_cast<void>(pending.inbox->next(ws::Status::connecting));
        check(fixture::wait_blocked(3s), "system resolver not entered");
        stop.request_stop();
        check(pending.stopped().error == std::errc::operation_canceled, "logical DNS cancellation");
        fixture::release();
        // Дожидаемся реального DNS drain через отдельный executor только
        // после снятия блокировки; новый тест использует новый Context.
        client->shutdown();
        Runtime deadline_runtime;
        auto next_client = take(ws::Client::create(deadline_runtime.io.get_executor(), o));
        Release deadline_release;
        fixture::set(fixture::Answer::blocked);
        auto timed = start(*next_client, {base + "/must-not-send", broad, {}, {}});
        static_cast<void>(timed.inbox->next(ws::Status::connecting));
        check(fixture::wait_blocked(3s), "DNS deadline fixture not entered");
        check(timed.stopped().error == std::errc::timed_out, "DNS timeout before physical release");
        fixture::release();
    }
}

int main(int argc, char** argv)
{
    try
    {
        check(argc >= 3, "fixture args");
        const std::string_view mode = argv[1];
        if (mode == "plain" && argc == 3) plain(std::string("ws://127.0.0.1:") + argv[2]);
        else if (mode == "dns" && argc == 3) dns_test(std::string("ws://") + std::string(qxs::test::dns::hostname) + ":" + argv[2]);
        else if (mode == "tls" && argc == 6)
            tls(std::string("wss://127.0.0.1:") + argv[2], std::string("wss://127.0.0.1:") + argv[3],
                std::string("wss://127.0.0.1:") + argv[4], argv[5]);
        else throw std::runtime_error("invalid fixture mode");
        std::cout << "WebSocket " << mode << ": OK\n";
        return 0;
    }
    catch (const std::exception& e)
    {
        std::cerr << "WebSocket test failed: " << e.what() << '\n';
        return 1;
    }
}
