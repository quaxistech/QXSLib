#include <qxs/server/server.hpp>
#include <qxs/http/client.hpp>
#include <qxs/websocket/client.hpp>
#include <qxs/net/unix.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/executor_work_guard.hpp>
#include <boost/asio/ip/address.hpp>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <cstring>
#include <memory>
#include <unistd.h>
#include <array>
#include <atomic>
#include <chrono>
#include <future>
#include <iostream>
#include <stdexcept>
#include <thread>

namespace
{
    using namespace std::chrono_literals;
    namespace net = qxs::net;
    namespace http = qxs::http;
    namespace ws = qxs::websocket;
    namespace server = qxs::server;
    void check(bool result, const char* message) { if (!result) throw std::runtime_error(message); }
    template<class T> T must(qxs::Result<T> result, const char* message)
    {
        if (!result) { std::cerr << message << ": " << result.error().message() << '\n'; throw std::runtime_error(message); }
        return std::move(*result);
    }
    void must(qxs::Result<void> result, const char* message)
    { if (!result) { std::cerr << message << ": " << result.error().message() << '\n'; throw std::runtime_error(message); } }
    template<class T> T wait(std::future<T>& f)
    {
        check(f.wait_for(10s) == std::future_status::ready, "callback deadline");
        return f.get();
    }
    struct Io
    {
        boost::asio::io_context context;
        boost::asio::executor_work_guard<boost::asio::io_context::executor_type> guard{boost::asio::make_work_guard(context)};
        std::thread worker{[this] { context.run(); }};
        ~Io() { context.stop(); if (worker.joinable()) worker.join(); }
        void drain() { guard.reset(); if (worker.joinable()) worker.join(); }
    };
    server::Handlers handlers(std::shared_ptr<std::atomic<unsigned>> calls, bool local)
    {
        server::Handlers h;
        h.http = [calls, local](server::Request r, server::Reply reply)
        {
            ++*calls;
            const bool peer = local ? r.peer.local && r.peer.uid.has_value() : r.peer.tls && !r.peer.certificate_sha256.empty();
            const bool auth = r.find_header("Authorization") == std::optional<std::string_view>{"Bearer test-only"};
            server::Response response;
            response.status = peer && auth && r.target == "/exact?x=%2F" ? 200U : 403U;
            response.body = std::move(r.body);
            static_cast<void>(reply.respond(std::move(response)));
        };
        h.upgrade = [local](const server::Request& r)
        {
            const bool peer = local ? r.peer.local && r.peer.uid.has_value() : r.peer.tls && !r.peer.certificate_sha256.empty();
            return server::UpgradeDecision{peer && r.find_header("Authorization") == std::optional<std::string_view>{"Bearer test-only"}, "", 403};
        };
        h.opened = [](server::WebSocket, const server::Request&) {};
        h.message = [](server::WebSocket socket, server::Message message)
        { static_cast<void>(socket.send(std::move(message), [](server::SendResult) {})); };
        return h;
    }
    void stop_server(server::Server& s)
    {
        must(s.request_stop(server::StopMode::drain), "server stop");
        const auto end = std::chrono::steady_clock::now() + 10s;
        while (!s.statistics().stopped && std::chrono::steady_clock::now() < end) std::this_thread::sleep_for(10ms);
        check(s.statistics().stopped && s.statistics().active == 0, "server drained");
    }
    net::EndpointPolicy policy(const std::string& url)
    {
        const auto parsed = must(net::parse_url(url), "parse origin");
        const std::array<boost::asio::ip::address, 1> addresses{boost::asio::ip::make_address("127.0.0.1")};
        return must(net::EndpointPolicy::trusted_origin(parsed, addresses), "trusted origin");
    }
    http::Outcome request(http::Client& c, const std::string& url, bool local)
    {
        http::Request r(url, must(net::Deadline::after(5s), "http deadline"), local ? net::EndpointPolicy::public_only() : policy(url));
        r.method = http::Method::post;
        r.headers.push_back({"Authorization", "Bearer test-only"});
        r.body = std::string("a\0b", 3);
        auto result = std::make_shared<std::promise<http::Outcome>>();
        auto future = result->get_future();
        must(c.async_request(std::move(r), [result](http::Outcome value) { result->set_value(std::move(value)); }), "http admission");
        return wait(future);
    }
    void http_ok(http::Options options, const std::string& url, bool local)
    {
        auto c = must(http::Client::create(std::move(options)), "HTTP client create");
        auto value = request(*c, url, local);
        if (!value) std::cerr << "HTTP outcome: " << value.error().code.message() << '\n';
        check(value && value->status == 200 && value->body == std::string("a\0b", 3), "HTTP exact target + binary body");
        must(c->shutdown(), "http shutdown");
    }
    void ws_roundtrip(Io& io, ws::Options options, const std::string& url, bool local, bool expect_open)
    {
        options.max_reconnects = 0;
        auto client = must(ws::Client::create(io.context.get_executor(), std::move(options)), "WS client create");
        struct Callbacks {
            std::promise<ws::Event> first, stopped;
            std::promise<ws::Message> received;
            bool published = false; // Только client strand.
        };
        auto state = std::make_shared<Callbacks>();
        auto open = state->first.get_future(), closed = state->stopped.get_future();
        auto data = state->received.get_future();
        ws::Handlers h;
        h.event = [state](ws::Event event)
        {
            if (!state->published && (event.status == ws::Status::open || event.status == ws::Status::disconnected || event.status == ws::Status::stopped))
            { state->published = true; state->first.set_value(event); }
            if (event.status == ws::Status::stopped) state->stopped.set_value(event);
        };
        h.message = [state](std::uint64_t, ws::Message message) { state->received.set_value(std::move(message)); };
        ws::Request r;
        r.url = url;
        if (!local) r.policy = policy(url);
        r.headers.push_back({"Authorization", "Bearer test-only"});
        auto connection = must(client->connect(std::move(r), std::move(h)), "ws connect admission");
        const auto event = wait(open);
        if (expect_open)
        {
            if (event.status != ws::Status::open) std::cerr << "WS event: " << event.error.message() << '\n';
            check(event.status == ws::Status::open, "WS upgrade");
            auto sent = std::make_shared<std::promise<ws::SendResult>>();
            auto completion = sent->get_future();
            must(connection->send(event.generation, {std::string("x\0y", 3), false}, must(net::Deadline::after(5s), "ws deadline"),
                [sent](ws::SendResult result) { sent->set_value(result); }), "send binary");
            check(wait(completion).delivery == ws::Delivery::written, "write complete");
            auto message = wait(data);
            check(!message.text && message.data == std::string("x\0y", 3), "binary WS unchanged");
            must(connection->close(), "ws close");
        }
        else check(event.status != ws::Status::open, "unauthorized peer cannot upgrade");
        static_cast<void>(wait(closed));
        connection.reset(); client->shutdown();
    }
}

int main(int argc, char** argv)
{
    if (argc != 7) return 2;
    try
    {
        Io io;
        auto calls = std::make_shared<std::atomic<unsigned>>(0);
        const std::string directory = argv[1];
        const auto uid = static_cast<std::uint32_t>(::geteuid());
        const auto gid = static_cast<std::uint32_t>(::getegid());
        const auto wrong = uid == 0 ? 1U : 0U;
        server::Options local_options;
        local_options.unix_path = directory + "/service.sock";
        local_options.unix_group = gid;
        local_options.unix_allowed_uids = {uid};
        auto listener = must(server::Server::listen(io.context.get_executor(), local_options, handlers(calls, true)), "group socket listen");
        struct stat st{};
        check(::stat(local_options.unix_path.c_str(), &st) == 0 && S_ISSOCK(st.st_mode) && (st.st_mode & 0777) == 0660 && st.st_gid == gid, "0660 socket");
        const net::UnixEndpoint endpoint{local_options.unix_path, uid, gid};
        http::Options http_options; http_options.local = endpoint;
        http_ok(http_options, "http://localhost/exact?x=%2F", true);
        auto wrong_options = http_options; wrong_options.local->server_uid = wrong;
        auto denied = must(http::Client::create(wrong_options), "wrong UID client");
        auto result = request(*denied, "http://localhost/exact?x=%2F", true);
        check(!result && result.error().delivery == http::Delivery::not_sent && calls->load() == 1, "wrong UID before HTTP bytes");
        must(denied->shutdown(), "wrong UID shutdown");
        auto local_client = must(http::Client::create(http_options), "local profile");
        http::Request bad("http://example.org/", must(net::Deadline::after(2s), "deadline"));
        check(!local_client->async_request(std::move(bad), [](http::Outcome) {}), "local cannot TCP fallback");
        must(local_client->shutdown(), "local shutdown");
        ws::Options ws_options; ws_options.local = endpoint;
        ws_roundtrip(io, ws_options, "ws://localhost/stream", true, true);
        ws_options.local->server_uid = wrong;
        ws_roundtrip(io, ws_options, "ws://localhost/stream", true, false);
        auto second = server::Server::listen(io.context.get_executor(), local_options, handlers(calls, true));
        check(!second && second.error() == std::errc::file_exists, "live listener namespace is occupied");
        auto recovery = local_options;
        recovery.unix_recover_stale = true;
        auto recovering = server::Server::listen(io.context.get_executor(), recovery, handlers(calls, true));
        check(!recovering && recovering.error() == std::errc::file_exists, "recovery cannot replace live listener");
        // Проверяем не только код отказа: исходный socket всё ещё доступен.
        http_ok(http_options, "http://localhost/exact?x=%2F", true);
        check(calls->load() == 2, "original listener still serves requests");
        stop_server(*listener);
        listener.reset();
        local_options.unix_allowed_uids = {wrong};
        listener = must(server::Server::listen(io.context.get_executor(), local_options, handlers(calls, true)), "denying group listener");
        auto no_acl = must(http::Client::create(http_options), "denied ACL client");
        check(!request(*no_acl, "http://localhost/exact?x=%2F", true) && calls->load() == 2, "UID allowlist rejects at accept");
        must(no_acl->shutdown(), "denied ACL shutdown"); stop_server(*listener);
        listener.reset();
        // Воспроизводим pathname после crash: прежний lock существует,
        // но ни один процесс не держит его и socket не слушает.
        const int stale = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        check(stale >= 0, "stale socket create");
        sockaddr_un address{}; address.sun_family = AF_UNIX;
        check(local_options.unix_path.size() < sizeof(address.sun_path), "stale path size");
        std::memcpy(address.sun_path, local_options.unix_path.c_str(), local_options.unix_path.size() + 1);
        const int bound = ::bind(stale, reinterpret_cast<sockaddr*>(&address), sizeof(address));
        static_cast<void>(::close(stale));
        check(bound == 0 && ::chmod(local_options.unix_path.c_str(), 0660) == 0, "stale socket bind");
        local_options.unix_allowed_uids = {uid};
        local_options.unix_recover_stale = true;
        listener = must(server::Server::listen(io.context.get_executor(), local_options, handlers(calls, true)), "stale recovery");
        stop_server(*listener); listener.reset();

        server::Options tls_options;
        tls_options.tls = server::TlsOptions{argv[2], argv[3], argv[4]};
        tls_options.allowed_hosts.clear();
        auto tls_server = must(server::Server::listen(io.context.get_executor(), tls_options, handlers(calls, false)), "mTLS listen");
        const auto authority = "127.0.0.1:" + std::to_string(tls_server->port());
        const auto https = "https://" + authority;
        http::Options tls_http; tls_http.tls.system_roots = false; tls_http.tls.ca_file = argv[4];
        tls_http.tls.identity = net::TlsIdentity{https + "/", argv[5], argv[6]};
        tls_http.http2 = false;
        http_ok(tls_http, https + "/exact?x=%2F", false);
        auto fixed = must(http::Client::create(tls_http), "fixed identity client");
        http::Request wrong_origin("https://example.org/", must(net::Deadline::after(5s), "origin deadline"));
        check(!fixed->async_request(std::move(wrong_origin), [](http::Outcome) {}), "mTLS identity cannot leave origin");
        must(fixed->shutdown(), "fixed identity shutdown");
        tls_http.tls.identity.reset();
        auto anonymous = must(http::Client::create(tls_http), "anonymous client");
        check(!request(*anonymous, https + "/exact?x=%2F", false) && calls->load() == 3, "mTLS requires client certificate");
        must(anonymous->shutdown(), "anonymous shutdown");
        ws::Options tls_ws; tls_ws.tls.system_roots = false; tls_ws.tls.ca_file = argv[4];
        tls_ws.tls.identity = net::TlsIdentity{"wss://" + authority + "/", argv[5], argv[6]};
        ws_roundtrip(io, tls_ws, "wss://" + authority + "/stream", false, true);
        tls_ws.tls.identity.reset();
        ws_roundtrip(io, tls_ws, "wss://" + authority + "/stream", false, false);
        stop_server(*tls_server);
        tls_server.reset();
        io.drain();
        std::cout << "QXSLib transport v2: OK\n";
        return 0;
    }
    catch (const std::exception& e) { std::cerr << "Transport v2: " << e.what() << '\n'; return 1; }
}
