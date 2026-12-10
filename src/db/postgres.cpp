#include "internal.hpp"
#include <qxs/db/postgres.hpp>
#include <libpq-fe.h>
#include <arpa/inet.h>
#include <poll.h>
#include <cerrno>
#include <charconv>
#include <cstdlib>
#include <cstring>
#include <memory>

namespace qxs::db
{
    namespace
    {
        using namespace detail;
        struct ConnDelete { void operator()(PGconn* p) const noexcept { if (p) PQfinish(p); } };
        struct ResultDelete { void operator()(PGresult* p) const noexcept { if (p) PQclear(p); } };
        using Conn = std::unique_ptr<PGconn, ConnDelete>;
        using PgResult = std::unique_ptr<PGresult, ResultDelete>;

        // poll блокирует только выделенный worker, не executor сетевого I/O.
        // Период до 25 ms позволяет проверять stop_token без отдельного потока.
        Outcome<short> ready(PGconn* db, short events, Control c)
        {
            for (;;)
            {
                if (auto v=check(c); !v) return std::unexpected(v.error());
                const int fd=PQsocket(db);
                if (fd<0) return std::unexpected(fail(Errc::connection_lost));
                const auto left=std::chrono::ceil<std::chrono::milliseconds>(c.deadline-Control::Clock::now());
                const int ms=static_cast<int>(std::clamp(left.count(),decltype(left.count()){0},decltype(left.count()){25}));
                pollfd p{fd,events,0};
                const int rc=::poll(&p,1,ms);
                if (rc<0 && errno==EINTR) continue;
                if (rc<0 || (p.revents&POLLNVAL)) return std::unexpected(fail(Errc::connection_lost));
                if (rc>0) return p.revents; // HUP/ERR тоже обрабатывает libpq.
            }
        }
        void ignore_notice(void*, const PGresult*) noexcept {} // Не выводим SQL/секреты в stderr.
        Failure pg_error(PGresult* r) noexcept
        {
            auto f=fail(Errc::sql);
            const char* state=PQresultErrorField(r,PG_DIAG_SQLSTATE);
            if (!state || std::strlen(state)!=5) return fail(Errc::connection_lost,true);
            std::copy_n(state,5,f.sqlstate.begin());
            const std::string_view s(state,5);
            if (s.starts_with("23")) f.code=make_error_code(Errc::constraint);
            else if (s=="40003" || s.starts_with("08")) { f.code=make_error_code(Errc::connection_lost); f.possibly_applied=true; }
            else if (s.starts_with("40")) f.code=make_error_code(Errc::serialization);
            else if (s=="55P03") f.code=make_error_code(Errc::busy);
            else if (s=="57014") f.code=make_error_code(Errc::canceled); // Включая server statement_timeout.
            return f;
        }
        int nibble(char c) noexcept
        {
            if (c>='0'&&c<='9') return c-'0';
            if (c>='a'&&c<='f') return c-'a'+10;
            if (c>='A'&&c<='F') return c-'A'+10;
            return -1;
        }
        class PgDriver final : public Driver
        {
        public:
            PgDriver(Conn c, Limits l) : Driver(l), conn_(std::move(c)) {}
            Backend backend() const noexcept override { return Backend::postgres; }
            Tx status() const noexcept override
            {
                if (!conn_ || PQstatus(conn_.get())!=CONNECTION_OK) return Tx::unknown;
                switch (PQtransactionStatus(conn_.get()))
                {
                    case PQTRANS_IDLE: return Tx::idle;
                    case PQTRANS_INTRANS: return Tx::active;
                    case PQTRANS_INERROR: return Tx::failed;
                    default: return Tx::unknown;
                }
            }
            void poison() noexcept override { conn_.reset(); }
            Outcome<void> reset(Control c) override
            {
                auto r=run("DISCARD ALL",{},c,true);
                if (!r) return std::unexpected(r.error());
                if (status()!=Tx::idle) return std::unexpected(fail(Errc::transaction_state));
                return {};
            }
            Outcome<Rows> run(std::string_view sql,const Parameters& p,Control c,bool internal,bool /*read_only*/ = false) override
            {
                if (!conn_) return std::unexpected(fail(Errc::connection_lost));
                if (auto v=check(c); !v) return std::unexpected(v.error());
                const std::string query(sql); // libpq требует NUL-terminated SQL.
                const auto n=p.size();
                std::vector<std::string> converted(n);
                std::vector<const char*> values(n,nullptr);
                std::vector<Oid> types(n,0);
                std::vector<int> lengths(n,0), formats(n,0);
                for (std::size_t i=0;i<n;++i)
                {
                    bool ok=std::visit([&](const auto& value) {
                        using T=std::decay_t<decltype(value)>;
                        if constexpr (std::is_same_v<T,std::nullptr_t>) return true;
                        else if constexpr (std::is_same_v<T,std::string>)
                        {
                            // libpq игнорирует length в text format. Embedded NUL
                            // нельзя молча обрезать; бинарные данные идут как bytea.
                            if (nul(value)) return false;
                            values[i]=value.c_str(); return true;
                        }
                        else if constexpr (std::is_same_v<T,Blob>)
                        {
                            types[i]=17; // bytea OID, официальный built-in type.
                            values[i]=value.empty()?"":reinterpret_cast<const char*>(value.data());
                            lengths[i]=static_cast<int>(value.size()); formats[i]=1; return true;
                        }
                        else
                        {
                            char buffer[128];
                            const auto conv=std::to_chars(buffer,buffer+sizeof(buffer),value);
                            if (conv.ec!=std::errc{}) return false;
                            converted[i].assign(buffer,conv.ptr);
                            values[i]=converted[i].c_str();
                            types[i]=std::is_same_v<T,std::int64_t>?20U:701U; // int8 / float8
                            return true;
                        }
                    },p[i]);
                    if (!ok) return std::unexpected(fail(Errc::invalid_argument));
                }
                // После dispatch любое исчезновение соединения считаем
                // неопределённым исходом. Не выполняем retry даже для SELECT:
                // SELECT может вызвать изменяющую состояние функцию.
                auto abandon=[&](Failure f)->Outcome<Rows>{ f.possibly_applied=true; poison(); return std::unexpected(f); };
                if (!PQsendQueryParams(conn_.get(),query.c_str(),static_cast<int>(n),types.data(),values.data(),lengths.data(),formats.data(),0))
                    return abandon(fail(Errc::connection_lost));
                // Single row mode обязателен: не копим весь PGresult до проверки лимитов.
                if (!PQsetSingleRowMode(conn_.get())) return abandon(fail(Errc::internal));
                for (;;)
                {
                    const int flushed=PQflush(conn_.get());
                    if (flushed==0) break;
                    if (flushed<0) return abandon(fail(Errc::connection_lost));
                    auto r=ready(conn_.get(),POLLIN|POLLOUT,c);
                    if (!r) return abandon(r.error());
                    if ((*r&(POLLIN|POLLERR|POLLHUP)) && !PQconsumeInput(conn_.get()))
                        return abandon(fail(Errc::connection_lost));
                }
                Rows out;
                std::size_t left=limits_.result_bytes;
                bool described=false, finished=false;
                std::optional<Failure> error;
                for (;;)
                {
                    if (auto v=check(c); !v) return abandon(v.error());
                    while (PQisBusy(conn_.get()))
                    {
                        auto r=ready(conn_.get(),POLLIN,c);
                        if (!r) return abandon(r.error());
                        if (!PQconsumeInput(conn_.get())) return abandon(fail(Errc::connection_lost));
                    }
                    PgResult result(PQgetResult(conn_.get()));
                    if (!result) break; // Только null означает конец обмена.
                    const auto kind=PQresultStatus(result.get());
                    if (kind==PGRES_FATAL_ERROR || kind==PGRES_NONFATAL_ERROR)
                    {
                        error=pg_error(result.get()); finished=true; continue;
                    }
                    if (kind!=PGRES_SINGLE_TUPLE && kind!=PGRES_TUPLES_OK && kind!=PGRES_COMMAND_OK)
                        return abandon(fail(Errc::sql)); // COPY / pipeline не входят в профиль.
                    if (finished) return abandon(fail(Errc::internal));
                    const int cols=PQnfields(result.get());
                    if (cols<0 || static_cast<std::size_t>(cols)>limits_.columns) return abandon(fail(Errc::limit));
                    if (!described)
                    {
                        for (int i=0;i<cols;++i)
                        {
                            const char* name=PQfname(result.get(),i);
                            if (!name || !charge(left,sizeof(std::string)+std::strlen(name))) return abandon(fail(Errc::limit));
                            out.columns.emplace_back(name);
                        }
                        described=true;
                    }
                    if (static_cast<std::size_t>(cols)!=out.columns.size()) return abandon(fail(Errc::internal));
                    for (int j=0;j<PQntuples(result.get());++j)
                    {
                        if (out.values.size()>=limits_.rows || !charge(left,sizeof(Row)+static_cast<std::size_t>(cols)*sizeof(Value)))
                            return abandon(fail(Errc::limit));
                        Row row; row.reserve(static_cast<std::size_t>(cols));
                        for (int i=0;i<cols;++i)
                        {
                            if (PQgetisnull(result.get(),j,i)) { row.emplace_back(nullptr); continue; }
                            const int length=PQgetlength(result.get(),j,i);
                            const char* data=PQgetvalue(result.get(),j,i);
                            if (length<0 || !data || !charge(left,static_cast<std::size_t>(length))) return abandon(fail(Errc::limit));
                            const std::string_view value(data,static_cast<std::size_t>(length));
                            if (PQftype(result.get(),i)==17)
                            {
                                if (!value.starts_with("\\x") || value.size()%2) return abandon(fail(Errc::sql));
                                Blob bytes; bytes.reserve((value.size()-2)/2);
                                for (std::size_t k=2;k<value.size();k+=2)
                                {
                                    const int a=nibble(value[k]), b=nibble(value[k+1]);
                                    if (a<0||b<0) return abandon(fail(Errc::sql));
                                    bytes.push_back(static_cast<std::byte>((a<<4)|b));
                                }
                                row.emplace_back(std::move(bytes));
                            }
                            else row.emplace_back(std::string(value)); // NUMERIC и BIGINT без потери точности.
                        }
                        out.values.push_back(std::move(row));
                    }
                    if (kind!=PGRES_SINGLE_TUPLE)
                    {
                        finished=true;
                        out.command=PQcmdStatus(result.get());
                        const std::string_view count=PQcmdTuples(result.get());
                        if (!count.empty())
                        {
                            std::uint64_t parsed=0;
                            const auto converted_count=std::from_chars(count.data(),count.data()+count.size(),parsed);
                            if (converted_count.ec!=std::errc{} || converted_count.ptr!=count.data()+count.size()) return abandon(fail(Errc::internal));
                            out.affected=parsed;
                        }
                    }
                }
                if (!finished || PQstatus(conn_.get())!=CONNECTION_OK) return abandon(fail(Errc::connection_lost));
                if (error)
                {
                    if (error->code==make_error_code(Errc::connection_lost)) poison();
                    return std::unexpected(*error);
                }
                // Не допускаем COMMIT AND CHAIN и другие transaction-control
                // команды в пользовательском SQL. Это проверка последствия,
                // не sandbox: SQL должен быть доверенным изначально.
                if (!internal && (out.command=="BEGIN" || out.command=="COMMIT" || out.command=="ROLLBACK" || out.command=="SAVEPOINT" || out.command=="RELEASE" || out.command=="PREPARE TRANSACTION"))
                    return abandon(fail(Errc::transaction_state));
                return out;
            }
        private:
            Conn conn_;
        };
    }

    Outcome<Session> connect_postgres(const PostgresOptions& o,Control c)
    {
        using namespace detail;
        if (auto v=check(c); !v) return std::unexpected(v.error());
        const bool local=!o.host.empty() && o.host.front()=='/';
        if (!valid_limits(o.limits) || o.host.empty() || o.database.empty() || o.user.empty() || !o.port ||
            o.statement_timeout.count()<1 || o.statement_timeout.count()>3600000 || !PQisthreadsafe() || PQlibVersion()<140000)
            return std::unexpected(fail(Errc::invalid_argument));
        for (const auto* s : {&o.host,&o.hostaddr,&o.database,&o.user,&o.password,&o.ca_file,&o.application_name})
            if (nul(*s) || s->size()>65536) return std::unexpected(fail(Errc::invalid_argument));
        // Один destination, без libpq multi-host и без неявного TCP fallback.
        if (o.host.find(',')!=std::string::npos || o.hostaddr.find(',')!=std::string::npos) return std::unexpected(fail(Errc::invalid_argument));
        if (local)
        {
            // Пустая строка в PQconnectStartParams допускает env fallback.
            // Поэтому явно отвергаем эту конфигурацию окружения для Unix.
            const char* env=std::getenv("PGHOSTADDR");
            if (!o.hostaddr.empty() || (env&&*env)) return std::unexpected(fail(Errc::invalid_argument));
        }
        else
        {
            in_addr a4{}; in6_addr a6{};
            if (o.ca_file.empty() || o.ca_file.front()!='/' ||
                (::inet_pton(AF_INET,o.hostaddr.c_str(),&a4)!=1 && ::inet_pton(AF_INET6,o.hostaddr.c_str(),&a6)!=1))
                return std::unexpected(fail(Errc::invalid_argument));
        }
        const char* service=std::getenv("PGSERVICE");
        if (service&&*service) return std::unexpected(fail(Errc::invalid_argument));
        try
        {
            const std::string port=std::to_string(o.port);
            const std::string options="-c statement_timeout="+std::to_string(o.statement_timeout.count())+
                " -c idle_in_transaction_session_timeout=60000 -c bytea_output=hex -c TimeZone=UTC -c search_path=public -c synchronous_commit=on";
            const char* keys[]={"host","hostaddr","port","dbname","user","password","sslmode","sslrootcert","ssl_min_protocol_version","gssencmode","application_name","client_encoding","options","target_session_attrs",nullptr};
            const char* values[]={o.host.c_str(),o.hostaddr.c_str(),port.c_str(),o.database.c_str(),o.user.c_str(),o.password.c_str(),local?"disable":"verify-full",o.ca_file.c_str(),"TLSv1.2","disable",o.application_name.c_str(),"UTF8",options.c_str(),"any",nullptr};
            // expand_dbname=0: database никогда не интерпретируется как URI.
            Conn conn(PQconnectStartParams(keys,values,0));
            if (!conn || PQstatus(conn.get())==CONNECTION_BAD) return std::unexpected(fail(Errc::connect));
            PQsetNoticeReceiver(conn.get(),ignore_notice,nullptr);
            // connectPoll сначала ожидает writable согласно libpq contract.
            short events=POLLOUT;
            for (;;)
            {
                auto r=ready(conn.get(),events,c);
                if (!r) return std::unexpected(r.error());
                const auto state=PQconnectPoll(conn.get());
                if (state==PGRES_POLLING_OK) break;
                if (state==PGRES_POLLING_FAILED) return std::unexpected(fail(Errc::connect));
                if (state==PGRES_POLLING_READING) events=POLLIN;
                else if (state==PGRES_POLLING_WRITING) events=POLLOUT;
                else return std::unexpected(fail(Errc::connect));
            }
            if ((!local && !PQsslInUse(conn.get())) || PQsetnonblocking(conn.get(),1)!=0)
                return std::unexpected(fail(Errc::connect));
            if (auto v=check(c); !v) return std::unexpected(v.error());
            return detail_session(std::make_unique<PgDriver>(std::move(conn),o.limits));
        }
        catch (...) { return std::unexpected(fail(Errc::internal)); }
    }
}
