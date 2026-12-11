#include "service.hpp"
#include <qxs/server/server.hpp>
#include <qxs/runtime.hpp>
#include <qxs/db/sqlite.hpp>
#include <qxs/db/postgres.hpp>
#include <qxs/db/journal.hpp>
#include <qxs/secrets.hpp>
#include <qxs/money.hpp>
#include <qxs/encoding.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/executor_work_guard.hpp>
#include <algorithm>
#include <array>
#include <atomic>
#include <filesystem>
#include <thread>
#include <openssl/crypto.h>

namespace qxs::example
{
    namespace
    {
        using namespace std::chrono_literals;
        using ops::Control;
        namespace srv = qxs::server;
        using db::OperationState;
        auto error(std::errc e) { return std::unexpected(std::make_error_code(e)); }
        db::Control db_control(Control c) { return {c.deadline,c.stop}; }
        bool absolute(const std::string& p)
        {
            if (p.empty() || p.find('\0') != std::string::npos) return false;
            const std::filesystem::path path(p);
            if (!path.is_absolute()) return false;
            for (const auto& part : path) if (part == "." || part == "..") return false;
            return true;
        }
        bool valid_id(std::string_view s)
        {
            return !s.empty() && s.size() <= 64 && std::ranges::all_of(s,[](char c){
                return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                    (c >= '0' && c <= '9') || c == '_' || c == '-';
            });
        }
        srv::Response response(unsigned status, std::string body)
        { return {status, {{"Content-Type","text/plain; charset=utf-8"},{"Cache-Control","no-store"}}, std::move(body),false}; }
        // Отдельный владелец I/O. При normal shutdown не вызываем stop()
        // io_context: операции закрытия должны получить свои callbacks.
        class Network final
        {
        public:
            boost::asio::io_context io;
            std::unique_ptr<srv::Server> server;
            Network() : work_(boost::asio::make_work_guard(io)) {}
            ~Network() { (void)finish({Control::Clock::now()+10s,{}}); }
            void start()
            {
                worker_ = std::jthread([this]{
                    try { io.run(); }
                    catch (...) { failed_ = true; io.stop(); }
                });
            }
            Result<void> quiesce()
            { return server ? server->request_stop() : Result<void>{}; }
            Result<void> finish(Control c) noexcept
            {
                bool fatal = false;
                if (server)
                {
                    // При истечении прикладного drain даём отдельный
                    // короткий срок transport abort. Не обещаем hard kill.
                    if (!server->request_stop()) fatal = true;
                    if (!worker_.joinable()) { work_.reset(); io.restart(); try { io.run(); } catch (...) { fatal=true; } }
                    else
                    {
                        while (!server->statistics().stopped && !failed_ && ops::check(c))
                            std::this_thread::sleep_for(2ms);
                        if (!server->statistics().stopped)
                        {
                            (void)server->request_stop(srv::StopMode::abort);
                            const auto until=Control::Clock::now()+3s;
                            while (!server->statistics().stopped && !failed_ && Control::Clock::now()<until)
                                std::this_thread::sleep_for(2ms);
                        }
                    }
                    fatal = fatal || !server->statistics().stopped || failed_;
                }
                work_.reset();
                // Аварийный fallback только при невозможности drain;
                // код завершения тогда обязательно сообщает ошибку.
                if (fatal) io.stop();
                if (worker_.joinable()) worker_.join();
                server.reset();
                if (fatal || failed_) return error(std::errc::io_error);
                return {};
            }
        private:
            boost::asio::executor_work_guard<boost::asio::io_context::executor_type> work_;
            std::atomic<bool> failed_{false};
            std::jthread worker_;
        };
        struct Store
        {
            std::unique_ptr<db::Pool> ledger, journal;
            bool postgres;
            Result<void> start(const Settings& s, Control c)
            {
                const db::SqliteOptions jo{.path=s.journal_path};
                auto jp=db::Pool::create({2,16},[jo](db::Control d){return db::open_sqlite(jo,d);});
                if (!jp) return std::unexpected(jp.error().code);
                journal=std::move(*jp);
                auto j=journal->acquire(db_control(c));
                if (!j) return std::unexpected(j.error().code);
                if (auto v=db::Journal::initialize(*j,db_control(c)); !v) return std::unexpected(v.error().code);
                db::Pool::Factory factory;
                if (postgres)
                {
                    db::PostgresOptions p;
                    p.host=s.postgres_socket; p.port=s.postgres_port; p.database=s.postgres_database; p.user=s.postgres_user;
                    factory=[p](db::Control d){return db::connect_postgres(p,d);};
                }
                else
                {
                    const db::SqliteOptions o{.path=s.ledger_path};
                    factory=[o](db::Control d){return db::open_sqlite(o,d);};
                }
                auto lp=db::Pool::create({2,16},std::move(factory));
                if (!lp) return std::unexpected(lp.error().code);
                ledger=std::move(*lp);
                auto l=ledger->acquire(db_control(c));
                if (!l) return std::unexpected(l.error().code);
                // SQLite TEXT и PostgreSQL NUMERIC возвращают точные строки.
                const std::array migrations{db::Migration{1,{postgres ?
                    "CREATE TABLE qxs_example_ledger(id TEXT PRIMARY KEY, fingerprint TEXT NOT NULL, amount NUMERIC NOT NULL)" :
                    "CREATE TABLE qxs_example_ledger(id TEXT PRIMARY KEY NOT NULL, fingerprint TEXT NOT NULL, amount TEXT NOT NULL) STRICT"}}};
                auto applied=db::migrate(*l,"qxslib.example.ledger",migrations,db_control(c));
                if (!applied) return std::unexpected(applied.error().code);
                return {};
            }
            void close() noexcept
            { if (ledger) ledger->close(); if (journal) journal->close(); ledger.reset(); journal.reset(); }
            db::Outcome<db::Rows> lookup(db::Session& l,std::string_view id,db::Control c) const
            { return l.execute(postgres ? "SELECT fingerprint,amount FROM qxs_example_ledger WHERE id=$1" :
                "SELECT fingerprint,amount FROM qxs_example_ledger WHERE id=?1", {std::string(id)},c); }
        };
        // Доверенный SQL фиксирован; тело запроса никогда не становится SQL.
        // Отдельный journal COMMIT предшествует ledger write. Два хранилища
        // не образуют распределённую транзакцию: uncertain требует проверки.
        srv::Response record(Store& s,std::string_view body,db::Control c)
        {
            const auto first=body.find('\n');
            if (first==body.npos) return response(400,"invalid record");
            const auto second=body.find('\n',first+1);
            if (second==body.npos || body.find('\n',second+1)!=body.npos || !valid_id(body.substr(0,first)))
                return response(400,"invalid record");
            const std::string id(body.substr(0,first));
            auto qty=decimal::Decimal::parse(body.substr(first+1,second-first-1));
            auto price=decimal::Decimal::parse(body.substr(second+1));
            if (!qty || !price || qty->negative() || qty->is_zero() || price->negative() || price->is_zero()) return response(400,"invalid amount");
            const auto base=money::Asset::parse("DEMO"), quote=money::Asset::parse("UNIT");
            if (!base || !quote) return response(500,"internal error");
            const auto p=money::Price::create(*base,*quote,*price);
            if (!p) return response(400,"invalid price");
            const auto amount=p->to_quote(money::Money(*base,*qty),8,decimal::Rounding::half_even);
            if (!amount) return response(400,"invalid notional");
            const auto fixed=amount->amount().format_fixed(8);
            const auto digest=crypto::hash(crypto::Digest::sha256,encoding::bytes(body));
            if (!fixed || !digest) return response(500,"internal error");
            const auto fingerprint=encoding::hex_encode(*digest);
            if (!fingerprint) return response(500,"internal error");
            auto j=s.journal->acquire(c); if (!j) return response(503,"journal unavailable");
            auto reserved=db::Journal::reserve(*j,{id,*fingerprint,{}},c);
            if (!reserved) return response(reserved.error().code==db::make_error_code(db::Errc::journal_conflict)?409U:503U,"reservation failed");
            if (reserved->operation.state==OperationState::confirmed)
            {
                // Защита от рассогласованного restore двух хранилищ.
                // Терминальную запись не воспроизводим; сверяем evidence.
                auto l=s.ledger->acquire(c); if (!l) return response(503,"ledger unavailable");
                auto rows=s.lookup(*l,id,c);
                if (!rows || rows->values.size()!=1 || rows->values[0].size()!=2) return response(409,"ledger evidence missing");
                const auto* h=std::get_if<std::string>(&rows->values[0][0]);
                const auto* v=std::get_if<std::string>(&rows->values[0][1]);
                if (!h || *h!=*fingerprint || !v) return response(409,"ledger evidence mismatch");
                auto stored=decimal::Decimal::parse(*v);
                if (!stored || *stored!=amount->amount()) return response(409,"ledger amount mismatch");
                return response(200,*fixed);
            }
            if (reserved->operation.state!=OperationState::reserved) return response(409,"reconciliation required");
            // Берём ledger lease до разрешения на запись, чтобы не создавать
            // лишнее uncertain при обычной нехватке соединений.
            auto l=s.ledger->acquire(c); if (!l) return response(503,"ledger unavailable");
            auto admitted=db::Journal::transition(*j,id,*fingerprint,OperationState::reserved,OperationState::uncertain,c);
            if (!admitted || !*admitted) return response(409,"reconciliation required");
            auto tx=l->begin(c,{.sqlite_immediate=!s.postgres});
            if (!tx) return response(503,"reconciliation required");
            auto inserted=tx->execute(s.postgres ? "INSERT INTO qxs_example_ledger VALUES($1,$2,$3::numeric)" :
                "INSERT INTO qxs_example_ledger VALUES(?1,?2,?3)", {id,*fingerprint,*fixed},c);
            if (!inserted || !tx->commit(c)) return response(503,"reconciliation required");
            auto confirmed=db::Journal::transition(*j,id,*fingerprint,OperationState::uncertain,OperationState::confirmed,c);
            if (!confirmed || !*confirmed) return response(503,"reconciliation required");
            return response(201,*fixed);
        }
        srv::Response reconcile(Store& s,std::string_view id,db::Control c)
        {
            if (!valid_id(id)) return response(400,"invalid id");
            auto j=s.journal->acquire(c); if (!j) return response(503,"journal unavailable");
            auto op=db::Journal::read(*j,id,c); if (!op) return response(503,"journal unavailable");
            if (!*op) return response(404,"not found");
            if ((**op).state!=OperationState::uncertain && (**op).state!=OperationState::confirmed)
                return response(409,"not confirmed");
            auto l=s.ledger->acquire(c); if (!l) return response(503,"ledger unavailable");
            auto rows=s.lookup(*l,id,c); if (!rows) return response(503,"ledger unavailable");
            // Отсутствие записи не доказывает неисполнение произвольной
            // внешней операции. Не делаем retry и не переводим в rejected.
            if (rows->values.size()!=1 || rows->values[0].size()!=2) return response(409,"no evidence");
            const auto* hash=std::get_if<std::string>(&rows->values[0][0]);
            const auto* value=std::get_if<std::string>(&rows->values[0][1]);
            if (!hash || *hash!=(**op).fingerprint || !value) return response(409,"no evidence");
            const auto amount=decimal::Decimal::parse(*value); if (!amount) return response(500,"invalid stored amount");
            const auto fixed=amount->format_fixed(8); if (!fixed) return response(500,"invalid stored amount");
            if ((**op).state==OperationState::uncertain)
            {
                auto done=db::Journal::transition(*j,id,*hash,OperationState::uncertain,OperationState::confirmed,c);
                if (!done || !*done) return response(409,"reconciliation required");
            }
            return response(200,*fixed);
        }
        bool authenticated(const srv::Request& r,const crypto::Secret& key)
        {
            auto signature=r.find_header("X-QXS-Signature");
            if (!signature || signature->size()!=64) return false;
            const auto bytes=encoding::hex_decode(*signature,32);
            if (!bytes) return false;
            const auto signed_text=r.target+"\n"+r.body;
            auto ok=crypto::verify_hmac(crypto::Mac::hmac_sha256,key.view(),encoding::bytes(signed_text),*bytes);
            return ok && *ok;
        }
    }
    Result<void> validate(const Settings& s)
    {
        if (!absolute(s.key_file) || !absolute(s.journal_path) ||
            (s.postgres_socket.empty() ? !absolute(s.ledger_path) : (!absolute(s.postgres_socket) || !s.ledger_path.empty() ||
                !s.postgres_port || !valid_id(s.postgres_user) || !valid_id(s.postgres_database)))) return error(std::errc::invalid_argument);
        if (s.key_file==s.journal_path || s.ledger_path==s.journal_path || s.ledger_path==s.key_file)
            return error(std::errc::invalid_argument);
        return {};
    }
    Result<crypto::Secret> load_key(const Settings& s)
    {
        auto raw=read_secret_file(s.key_file,32); if (!raw) return std::unexpected(raw.error());
        struct Wipe { std::string& s; ~Wipe(){ OPENSSL_cleanse(s.data(),s.size()); } } wipe{*raw};
        if (raw->size()!=32) return error(std::errc::invalid_argument);
        return crypto::Secret::copy(encoding::bytes(*raw));
    }
    Result<void> run(const Settings& s,const crypto::Secret& key,process::Signals& signals,const std::function<void(std::uint16_t)>& ready)
    {
        if (auto v=validate(s); !v) return v;
        if (key.size()!=32 || !ready) return error(std::errc::invalid_argument);
        Store store{nullptr,nullptr,!s.postgres_socket.empty()};
        Network network;
        // Runtime уничтожается первым при исключении. Захваты hooks живут
        // дольше него; I/O полностью drain до уничтожения Store и key.
        auto made=runtime::Runtime::create(); if (!made) return std::unexpected(made.error());
        auto rt=std::move(*made);
        auto dep=rt->health().add({"ledger",health::Scope::readiness,true,3s});
        auto count=rt->metrics().add({"example_requests_total","Accepted HTTP requests",metrics::Kind::counter,{}, {}});
        if (!dep || !count) return error(std::errc::io_error);
        auto registered=rt->add({"storage",[&](Control c){return store.start(s,c);},{},[&](Control){store.close();return Result<void>{};}});
        if (!registered) return registered;
        registered=rt->add({"listener",[&](Control)->Result<void>{
            srv::Handlers handlers;
            handlers.http=[&,metric=*count](srv::Request request,srv::Reply reply){
                (void)metric.increment();
                if (request.method=="GET" && (request.target=="/livez" || request.target=="/readyz"))
                {
                    auto snap=rt->health().snapshot();
                    bool ok=snap && (request.target=="/livez"?snap->live:snap->ready);
                    (void)reply.respond(response(ok?200U:503U,ok?"ok":"unavailable"));return;
                }
                if (request.method=="GET" && request.target=="/metrics")
                {
                    auto out=rt->metrics().prometheus();
                    auto r=response(out?200U:503U,out?std::move(*out):"unavailable");
                    r.headers[0].value="text/plain; version=0.0.4; charset=utf-8";
                    (void)reply.respond(std::move(r));return;
                }
                if (request.method!="POST" || (request.target!="/record" && request.target!="/reconcile"))
                { (void)reply.respond(response(404,"not found"));return; }
                auto snap=rt->health().snapshot();
                if (!snap || !snap->ready) { (void)reply.respond(response(503,"not ready"));return; }
                if (!authenticated(request,key)) { (void)reply.respond(response(403,"denied"));return; }
                // Reply — weak epoch handle. Никаких блокирующих DB queries
                // на strand. Абсолютный deadline переносится в оба пула.
                auto accepted=rt->pool().submit([&,request=std::move(request),reply](Control c)->Result<void>{
                    try { return reply.respond(request.target=="/record" ? record(store,request.body,db_control(c)) : reconcile(store,request.body,db_control(c))); }
                    catch (...) { return reply.respond(response(500,"internal error")); }
                },{Control::Clock::now()+5s,{}});
                if (!accepted) (void)reply.respond(response(503,"busy"));
            };
            // Только loopback, публичные синтетические данные; не пример
            // production WS authentication. Origin браузера запрещён.
            handlers.upgrade=[](const srv::Request& r){return srv::UpgradeDecision{r.target=="/events" && !r.find_header("Origin"),"",403};};
            handlers.opened=[](srv::WebSocket ws,const srv::Request&){(void)ws.send({srv::MessageKind::text,"ready"},[](srv::SendResult){});};
            handlers.message=[](srv::WebSocket ws,srv::Message msg){(void)ws.send(std::move(msg),[](srv::SendResult){});};
            srv::Options options;options.port=s.port;options.max_request_bytes=1024;options.application_timeout=8s;options.shutdown_timeout=5s;
            auto listener=srv::Server::listen(network.io.get_executor(),options,std::move(handlers));
            if (!listener) return std::unexpected(listener.error());
            network.server=std::move(*listener);network.start();return {};
        },[&](Control){return network.quiesce();},[&](Control c){return network.finish(c);}});
        if (!registered) return registered;
        if (auto started=rt->start({Control::Clock::now()+15s,{}}); !started) return started;
        auto schedule=rt->scheduler().add({Control::Clock::now(),250ms,2s,concurrency::Cadence::fixed_delay},[&,dependency=*dep](Control c)->Result<void>{
            // Единый порядок lease: journal, затем ledger.
            auto j=store.journal->acquire(db_control(c));
            auto l=store.ledger->acquire(db_control(c));
            bool ok=l && j && l->execute("SELECT 1",{},db_control(c)) && j->execute("SELECT 1",{},db_control(c));
            return rt->health().report(dependency,ok?health::Status::healthy:health::Status::unhealthy);
        });
        if (!schedule) return std::unexpected(schedule.error());
        ready(network.server->port());
        auto signal=signals.wait();
        auto stopped=rt->shutdown(concurrency::StopMode::drain,{Control::Clock::now()+12s,{}});
        if (!signal) return std::unexpected(signal.error());
        return stopped;
    }
}
