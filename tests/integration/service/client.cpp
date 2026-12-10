#include "service.hpp"
#include <qxs/http/client.hpp>
#include <qxs/websocket/client.hpp>
#include <qxs/net/url.hpp>
#include <qxs/encoding.hpp>
#include <qxs/math.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/executor_work_guard.hpp>
#include <array>
#include <charconv>
#include <future>
#include <iostream>
#include <stdexcept>
#include <thread>

namespace
{
    using namespace std::chrono_literals;
    namespace http=qxs::http;
    namespace ws=qxs::websocket;
    namespace net=qxs::net;
    void check(bool b,const char* label) { if (!b) throw std::runtime_error(label); }
    template<class T> T take(qxs::Result<T> r,const char* label)
    { check(bool(r),label);return std::move(*r); }
    template<class T> T wait(std::future<T>& f,const char* label)
    { check(f.wait_for(8s)==std::future_status::ready,label);return f.get(); }
    // Политика разрешает только точный loopback origin тестового listener.
    // Не используем allow_all и не отключаем защиту Net для частных адресов.
    net::EndpointPolicy policy(const std::string& base)
    {
        const auto url=take(net::parse_url(base),"parse local origin");
        const std::array<boost::asio::ip::address,1> ip{boost::asio::ip::make_address("127.0.0.1")};
        return take(net::EndpointPolicy::trusted_origin(url,ip),"local origin policy");
    }
    void http_roundtrip(const std::string& authority,const qxs::crypto::Secret& key)
    {
        http::Options opts;opts.http2=false;
        auto client=take(http::Client::create(opts),"HTTP client");
        const std::string base="http://"+authority;
        const std::string body="cpp-client\n0.25\n1.2";
        auto mac=take(qxs::crypto::hmac(qxs::crypto::Mac::hmac_sha256,key.view(),qxs::encoding::bytes("/record\n"+body)),"HMAC");
        auto signature=take(qxs::encoding::hex_encode(mac),"HEX");
        // Promise владеет callback, а не стековым объектом: timeout теста
        // не превращается в use-after-free при shutdown клиента.
        auto send=[&](bool write){
            http::Request request(base+(write?"/record":"/readyz"),take(net::Deadline::after(5s),"deadline"),policy(base));
            if (write) { request.method=http::Method::post;request.body=body;request.headers={{"X-QXS-Signature",signature}}; }
            std::promise<http::Outcome> p;auto f=p.get_future();
            check(bool(client->async_request(std::move(request),[p=std::move(p)](http::Outcome value) mutable {p.set_value(std::move(value));})),"HTTP admission");
            auto r=wait(f,"HTTP completion");check(bool(r),"HTTP outcome");return std::move(*r);
        };
        auto first=send(false);check(first.status==200 && first.body=="ok","HTTP readiness");
        auto created=send(true);check(created.status==201 && created.body=="0.30000000","HTTP signed write");
        auto repeated=send(true);check(repeated.status==200 && repeated.body==created.body,"HTTP idempotent retry");
        qxs::math::Moments elapsed;
        check(bool(elapsed.add(static_cast<long double>(created.elapsed.count()))),"metrics sample");
        check(bool(elapsed.add(static_cast<long double>(repeated.elapsed.count()))) && elapsed.count()==2,"metrics count");
        check(bool(client->shutdown()),"HTTP shutdown");
    }
    struct Loop
    {
        boost::asio::io_context io;
        boost::asio::executor_work_guard<boost::asio::io_context::executor_type> work=boost::asio::make_work_guard(io);
        std::jthread worker{[this]{io.run();}};
        ~Loop(){work.reset();worker.join();}
    };
    struct Events
    {
        std::promise<std::uint64_t> opened;
        std::promise<void> stopped;
        std::promise<ws::Message> welcome,echo;
        bool open_seen=false,stop_seen=false;
        unsigned messages=0;
        // Обработчики одного WS Client выполняются на одном strand.
        // Main читает только futures, не эти счётчики.
    };
    void websocket_roundtrip(const std::string& authority)
    {
        auto state=std::make_shared<Events>();
        auto opened=state->opened.get_future();auto stopped=state->stopped.get_future();
        auto welcome=state->welcome.get_future();auto echo=state->echo.get_future();
        Loop loop; // Connection и Client уничтожаются раньше loop.
        ws::Options options;options.max_reconnects=0;
        auto client=take(ws::Client::create(loop.io.get_executor(),options),"WS client");
        const std::string base="ws://"+authority;
        ws::Request request;request.url=base+"/events";request.policy=policy(base);
        ws::Handlers h;
        h.event=[state](ws::Event e){
            if (e.status==ws::Status::open && !state->open_seen)
            { state->open_seen=true;state->opened.set_value(e.generation); }
            if (e.status==ws::Status::stopped && !state->stop_seen)
            { state->stop_seen=true;state->stopped.set_value(); }
        };
        h.message=[state](std::uint64_t,ws::Message m){
            if (state->messages==0) state->welcome.set_value(std::move(m));
            else if (state->messages==1) state->echo.set_value(std::move(m));
            ++state->messages;
        };
        auto connection=take(client->connect(std::move(request),std::move(h)),"WS admission");
        const auto generation=wait(opened,"WS open");
        const auto initial=wait(welcome,"server push");check(initial.text && initial.data=="ready","WS welcome");
        std::promise<ws::SendResult> p;auto completed=p.get_future();
        const std::string binary{"a\0b\xff",4};
        check(bool(connection->send(generation,{binary,false},take(net::Deadline::after(5s),"WS deadline"),
            [p=std::move(p)](ws::SendResult r) mutable {p.set_value(r);})),"WS send admission");
        const auto sent=wait(completed,"WS send completion");check(!sent.error && sent.delivery==ws::Delivery::written,"WS delivery");
        const auto received=wait(echo,"WS echo");check(!received.text && received.data==binary,"WS binary roundtrip");
        check(bool(connection->close()),"WS close admission");
        check(stopped.wait_for(8s)==std::future_status::ready,"WS stopped");stopped.get();
        connection.reset();client->shutdown();client.reset();
        // Loop::~Loop снимает work guard и дожидается настоящего drain.
    }
}
int main(int argc,char** argv)
{
    try
    {
        check(argc==3,"arguments");
        unsigned p=0;const std::string_view text=argv[1];const auto parsed=std::from_chars(text.data(),text.data()+text.size(),p);
        check(parsed.ec==std::errc{} && parsed.ptr==text.data()+text.size() && p>0 && p<=65535,"port");
        qxs::example::Settings s;s.key_file=argv[2];auto key=take(qxs::example::load_key(s),"secret");
        const std::string authority="127.0.0.1:"+std::to_string(p);
        http_roundtrip(authority,key);websocket_roundtrip(authority);
        // Реальное дочернее приложение: без shell и унаследованного env.
        qxs::process::Request child;child.executable="/usr/bin/true";
        auto result=qxs::process::run(child);check(result && result->success(),"process composition");
        std::cout<<"QXS client integration: OK\n";return 0;
    }
    catch(const std::exception& e){std::cerr<<"Client integration failed: "<<e.what()<<'\n';return 1;}
}
