#include <qxs/server/server.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/executor_work_guard.hpp>

#include <atomic>
#include <chrono>
#include <iostream>
#include <mutex>
#include <sstream>
#include <string_view>
#include <thread>
#include <unistd.h>

namespace
{
    namespace srv = qxs::server;
    using namespace std::chrono_literals;

    // Этот executable — реальное приложение-потребитель. Python подключается
    // к настоящему listener; stdin используется только для детерминированных
    // управляющих команд теста, никогда не в production module.
    struct TestState
    {
        std::mutex mutex;
        srv::Reply held, previous;
        srv::WebSocket websocket;
        std::atomic<std::uint64_t> requests{0}, opened{0}, closed{0}, written{0},
            not_sent{0}, possibly_sent{0}, timed_sends{0}, failures{0}, close_code{0};
        void require(bool condition) noexcept
        { if (!condition) failures.fetch_add(1); }
        srv::SendHandler completion()
        {
            // Некопируемый capture подтверждает move_only_function contract.
            return [this, marker = std::make_unique<int>(42)](srv::SendResult result)
            {
                require(*marker == 42);
                if (result.delivery == srv::Delivery::written) { written.fetch_add(1); require(!result.error); }
                else
                {
                    require(bool(result.error));
                    if (result.delivery == srv::Delivery::not_sent) not_sent.fetch_add(1);
                    else possibly_sent.fetch_add(1);
                    if (result.error == std::errc::timed_out) timed_sends.fetch_add(1);
                }
            };
        }
        srv::Reply reply_copy() { std::lock_guard lock(mutex); return held; }
        srv::Reply previous_copy() { std::lock_guard lock(mutex); return previous; }
        srv::WebSocket ws_copy() { std::lock_guard lock(mutex); return websocket; }
    };
    bool header(const srv::Request& r, std::string_view name, std::string_view value)
    {
        // Проверяем публичный case-insensitive accessor.
        auto found = r.find_header(name);
        return found && *found == value;
    }
    srv::Handlers handlers(TestState& state, std::size_t message_limit, std::size_t response_limit)
    {
        srv::Handlers h;
        h.http = [&state, response_limit](srv::Request request, srv::Reply reply)
        {
            srv::Response response;
            if (request.target == "/hold" || request.target == "/timeout")
            {
                { std::lock_guard lock(state.mutex); state.previous = state.held; state.held = reply; }
                state.requests.fetch_add(1);
                return;
            }
            state.requests.fetch_add(1);
            if (request.target == "/throw") throw std::runtime_error("test handler");
            if (request.target == "/echo") response.body = std::move(request.body);
            else if (request.target.starts_with("/target")) response.body = request.target;
            else if (request.target == "/peer")
            {
                response.body = std::string(request.peer.local ? "unix" : (request.peer.tls ? "tls" : "tcp")) + "|" +
                    request.peer.address + "|" + (request.peer.uid ? std::to_string(*request.peer.uid) : "-") + "|" +
                    request.peer.certificate_sha256;
            }
            else if (request.target == "/no-content") response.status = 204;
            else if (request.target == "/not-modified") response.status = 304;
            else if (request.target == "/reset-content") response.status = 205;
            else if (request.target == "/teapot") { response.status = 418; response.body = "tea"; }
            else if (request.target == "/invalid-response")
            {
                // Invalid admission не потребляет единственное право ответить.
                srv::Response bad;
                bad.headers.push_back({"X-Test", "x\r\nInjected: yes"});
                auto injection = reply.respond(bad);
                state.require(!injection && injection.error() == srv::Errc::invalid_response);
                bad.headers = {{"Content-Length", "999"}};
                auto framing = reply.respond(bad);
                state.require(!framing && framing.error() == srv::Errc::invalid_response);
                bad.headers.clear(); bad.status = 204; bad.body = "invalid";
                auto no_body = reply.respond(bad);
                state.require(!no_body && no_body.error() == srv::Errc::invalid_response);
                bad.status = 200; bad.body.assign(response_limit + 1, 'x');
                auto oversized = reply.respond(std::move(bad));
                state.require(!oversized && oversized.error() == srv::Errc::invalid_response);
                response.body = "valid";
            }
            else
            {
                response.body = "hello";
                response.headers = {{"Set-Cookie", "a=1"}, {"Set-Cookie", "b=2"}};
            }
            state.require(bool(reply.respond(std::move(response))));
            auto duplicate = reply.respond({});
            state.require(!duplicate && duplicate.error() == srv::Errc::stale_handle);
        };
        h.upgrade = [](const srv::Request& request) -> srv::UpgradeDecision
        {
            if (!header(request, "authorization", "Bearer fixture") ||
                !header(request, "Origin", "https://gateway.test")) return {};
            if (request.target == "/ws-bad-protocol") return {true, "unoffered", 403};
            if (request.target == "/ws" || request.target == "/ws-queue" || request.target == "/ws-bytes")
                return {true, "qx.v1", 403};
            return {};
        };
        h.opened = [&state, message_limit](srv::WebSocket ws, const srv::Request& request)
        {
            { std::lock_guard lock(state.mutex); state.websocket = ws; }
            auto invalid = ws.send({srv::MessageKind::text, "\xc0\x80"}, state.completion());
            state.require(!invalid && invalid.error() == srv::Errc::invalid_message);
            if (request.target == "/ws-queue")
            {
                // На strand: wake не выполняется inline, поэтому queue точно
                // заполнится до начала первой async_write без sleep/barrier race.
                for (int i = 0; i < 3; ++i)
                    state.require(bool(ws.send({srv::MessageKind::text, std::to_string(i)}, state.completion())));
                auto full = ws.send({srv::MessageKind::text, "overflow"}, state.completion());
                state.require(!full && full.error() == srv::Errc::queue_full);
            }
            else if (request.target == "/ws-bytes")
            {
                for (int i = 0; i < 2; ++i)
                    state.require(bool(ws.send({srv::MessageKind::binary, std::string(message_limit, 'x')}, state.completion())));
                auto full = ws.send({srv::MessageKind::text, "x"}, state.completion());
                state.require(!full && full.error() == srv::Errc::queue_full);
            }
            else state.require(bool(ws.send({srv::MessageKind::text, "welcome"}, state.completion())));
            state.opened.fetch_add(1);
        };
        h.message = [&state](srv::WebSocket ws, srv::Message message)
        {
            if (message.kind == srv::MessageKind::text && message.data == "close")
            { state.require(bool(ws.close())); return; }
            if (message.kind == srv::MessageKind::text && message.data == "throw")
                throw std::runtime_error("test WS handler");
            state.require(bool(ws.send(std::move(message), state.completion())));
        };
        h.closed = [&state](std::uint64_t, srv::Failure failure)
        { state.close_code.store(failure.websocket_close_code); state.closed.fetch_add(1); };
        h.error = [](std::uint64_t, srv::Failure) {};
        return h;
    }
    template<class Predicate>
    bool wait_for(Predicate predicate)
    {
        const auto deadline = std::chrono::steady_clock::now() + 8s;
        while (!predicate())
        {
            if (std::chrono::steady_clock::now() >= deadline) return false;
            std::this_thread::sleep_for(2ms);
        }
        return true;
    }
    void print_result(bool success) { std::cout << (success ? "OK" : "FAIL") << std::endl; }
    void stats(const srv::Server& server, const TestState& state)
    {
        const auto s = server.statistics();
        std::cout << "accepted=" << s.accepted << " rejected=" << s.rejected << " active=" << s.active
                  << " requests=" << state.requests.load() << " http_requests=" << s.http_requests
                  << " responses=" << s.http_responses << " opened=" << state.opened.load()
                  << " closed=" << state.closed.load() << " received=" << s.messages_received
                  << " sends=" << s.sends_accepted << " completed=" << s.sends_completed
                  << " written=" << state.written.load() << " not_sent=" << state.not_sent.load()
                  << " possibly_sent=" << state.possibly_sent.load() << " timed_sends=" << state.timed_sends.load()
                  << " errors=" << s.errors << " timeouts=" << s.timeouts << " close_code=" << state.close_code.load()
                  << " stopping=" << s.stopping << " stopped=" << s.stopped << " failures=" << state.failures.load() << std::endl;
    }
    bool invalid_options(boost::asio::io_context& io)
    {
        srv::Options o;
        o.max_connections = 0;
        if (srv::Server::listen(io.get_executor(), o, {})) return false;
        o = {}; o.max_buffer_budget = 1;
        auto budget = srv::Server::listen(io.get_executor(), o, {});
        if (budget || budget.error() != srv::Errc::resource_limit) return false;
        o = {}; o.address = "0.0.0.0";
        auto public_plain = srv::Server::listen(io.get_executor(), o, {});
        if (public_plain || public_plain.error() != std::errc::permission_denied) return false;
        o = {}; o.allowed_hosts = {"a..b"};
        if (srv::Server::listen(io.get_executor(), o, {})) return false;
        o = {}; o.unix_path = "relative.sock";
        if (srv::Server::listen(io.get_executor(), o, {})) return false;
        o = {}; o.tls = srv::TlsOptions{"/nonexistent-qxs-cert.pem", "/nonexistent-qxs-key.pem", {}};
        if (srv::Server::listen(io.get_executor(), o, {})) return false;
        return true;
    }
}

int main(int argc, char** argv)
{
    try
    {
        if (argc < 2) return 2;
        const std::string mode = argv[1];
        boost::asio::io_context io;
        if (!invalid_options(io)) { std::cerr << "invalid options test failed\n"; return 1; }
        srv::Options o;
        o.max_connections = 4; o.max_connections_per_ip = 3;
        o.max_header_bytes = 4096; o.max_header_fields = 32;
        o.max_request_bytes = 4096; o.max_response_bytes = 4096;
        o.max_requests_per_connection = 5;
        o.max_message_bytes = 4096; o.max_queue_bytes = 8192; o.max_queue_messages = 3;
        o.handshake_timeout = 1500ms; o.read_timeout = 1500ms; o.application_timeout = 700ms;
        o.write_timeout = 1000ms; o.idle_timeout = 1200ms; o.close_timeout = 1200ms; o.shutdown_timeout = 3000ms;
        o.allowed_hosts = {"gateway.test"};
        if (mode == "tls" || mode == "mtls")
        {
            if (argc != (mode == "mtls" ? 5 : 4)) return 2;
            o.tls = srv::TlsOptions{argv[2], argv[3], mode == "mtls" ? argv[4] : ""};
        }
        else if (mode == "unix" || mode == "unix_invalid")
        {
            if (argc != 3) return 2;
            o.unix_path = argv[2];
        }
        else if (mode == "pressure")
        {
            o.max_message_bytes = 16 * 1024 * 1024; o.max_queue_bytes = o.max_message_bytes + 4096;
            o.idle_timeout = 3000ms;
        }
        else if (mode != "plain") return 2;
        TestState state;
        auto result = srv::Server::listen(io.get_executor(), o, handlers(state, o.max_message_bytes, o.max_response_bytes));
        if (mode == "unix_invalid") { print_result(!result); return result ? 1 : 0; }
        if (!result) { std::cerr << "listen: " << result.error().message() << '\n'; return 1; }
        auto server = std::move(*result);
        // Проверка второго bind в тот же pathname: не удаляем первый socket.
        if (mode == "unix")
        {
            auto duplicate = srv::Server::listen(io.get_executor(), o, {});
            if (duplicate)
            {
                std::cerr << "duplicate Unix listener unexpectedly started\n";
                return 1;
            }
            if (duplicate.error() != std::errc::file_exists)
            {
                std::cerr << "duplicate Unix listener: expected file_exists, got "
                          << duplicate.error().category().name() << ':' << duplicate.error().value()
                          << ' ' << duplicate.error().message() << '\n';
                return 1;
            }
        }
        auto work = boost::asio::make_work_guard(io);
        std::jthread a([&] { io.run(); });
        std::jthread b([&] { io.run(); });
        std::cout << "READY " << server->port() << std::endl;
        std::string line;
        while (std::getline(std::cin, line))
        {
            std::istringstream input(line); std::string command; input >> command;
            std::uint64_t count = 0;
            if (command == "STATS") stats(*server, state);
            else if (command == "WAIT_HTTP") { input >> count; print_result(wait_for([&]{return state.requests.load() >= count;})); }
            else if (command == "WAIT_WS") { input >> count; print_result(wait_for([&]{return state.opened.load() >= count;})); }
            else if (command == "WAIT_CLOSED") { input >> count; print_result(wait_for([&]{return state.closed.load() >= count;})); }
            else if (command == "WAIT_SEND") { input >> count; print_result(wait_for([&]{return server->statistics().sends_completed >= count;})); }
            else if (command == "WAIT_ACTIVE") { input >> count; print_result(wait_for([&]{return server->statistics().active == count;})); }
            else if (command == "REPLY")
            {
                std::string body; input >> body;
                srv::Response response; response.body = std::move(body);
                print_result(bool(state.reply_copy().respond(std::move(response))));
            }
            else if (command == "STALE")
            {
                auto stale = state.reply_copy().respond({});
                print_result(!stale && stale.error() == srv::Errc::stale_handle);
            }
            else if (command == "OLD")
            {
                auto stale = state.previous_copy().respond({});
                print_result(!stale && stale.error() == srv::Errc::stale_handle);
            }
            else if (command == "PUSH_CONCURRENT")
            {
                const auto ws = state.ws_copy();
                std::atomic<unsigned> admitted{0};
                auto producer = [&](unsigned i)
                {
                    if (ws.send({srv::MessageKind::text, "producer" + std::to_string(i)}, state.completion()))
                        admitted.fetch_add(1);
                };
                std::jthread p1(producer, 1U), p2(producer, 2U), p3(producer, 3U);
                p1.join(); p2.join(); p3.join();
                print_result(admitted.load() == 3);
            }
            else if (command == "PUSH")
            {
                std::string body; input >> body;
                print_result(bool(state.ws_copy().send({srv::MessageKind::text, std::move(body)}, state.completion())));
            }
            else if (command == "PUSH_BIG")
                print_result(bool(state.ws_copy().send({srv::MessageKind::binary, std::string(o.max_message_bytes, 'z')}, state.completion())));
            else if (command == "CLOSE") print_result(bool(state.ws_copy().close()));
            else if (command == "STALE_WS")
            {
                auto stale = state.ws_copy().send({}, state.completion());
                print_result(!stale && stale.error() == srv::Errc::stale_handle);
            }
            else if (command == "DRAIN") print_result(bool(server->request_stop()));
            else if (command == "ABORT") print_result(bool(server->request_stop(srv::StopMode::abort)));
            else if (command == "WAIT_STOP") print_result(wait_for([&]{return server->statistics().stopped;}));
            else if (command == "EXIT") break;
            else print_result(false);
        }
        const auto stop = server->request_stop(srv::StopMode::abort);
        if (!stop || !wait_for([&]{return server->statistics().stopped;}))
        { std::cerr << "server shutdown failed\n"; io.stop(); }
        work.reset(); a.join(); b.join();
        const auto s = server->statistics();
        if (!s.stopped || s.sends_accepted != s.sends_completed || state.failures.load() != 0 || state.closed.load() != state.opened.load())
        { stats(*server, state); return 1; }
        std::cout << "EXIT" << std::endl;
        return 0;
    }
    catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
}
