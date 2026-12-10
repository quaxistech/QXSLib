#include "db_test_support.hpp"
#include <qxs/db/postgres.hpp>
#include <future>
#include <latch>
#include <thread>
#include <charconv>
#include <limits>

using namespace test;
using namespace std::chrono_literals;
namespace
{
    void wire(const PostgresOptions& o)
    {
        // Небольшой scripted peer проверяет libpq protocol и отказоустойчивость,
        // НЕ подменяет PostgreSQL server в тестах SQL/transactions.
        auto s=must(connect_postgres(o),"wire connect");
        auto r=must(s.execute("SELECT wire_values"),"wire rows");
        const Blob blob{std::byte{0},std::byte{255}};
        require(r.values==std::vector<Row>{{std::string("12345678901234567890.123456789"),blob,std::string{},nullptr}},"wire exact result");
        auto error=s.execute("SELECT wire_error");
        require(is_error(error,Errc::constraint)&&std::string_view(error.error().sqlstate.data())=="23505","wire SQLSTATE");
        require(s.valid(),"drained server error");
        {
            auto tx=must(s.begin(),"wire begin");
            // Сторона fixture принимает COMMIT и закрывает сокет без ответа.
            auto commit=tx.commit(within(2s));
            require(!commit&&commit.error().possibly_applied,"lost commit uncertain");
            require(!s.valid(),"lost connection poisoned");
        }
        auto slow=must(connect_postgres(o),"wire timeout connect");
        auto timed=slow.execute("SELECT wire_sleep",{},within(50ms));
        require(is_error(timed,Errc::timeout)&&timed.error().possibly_applied&&!slow.valid(),"wire timeout discards handle");
        auto limited=o; limited.limits.rows=2;
        auto l=must(connect_postgres(limited),"wire limit connect");
        auto rows=l.execute("SELECT wire_many");
        require(is_error(rows,Errc::limit)&&!l.valid(),"single row limit discards handle");
        std::stop_source source; source.request_stop();
        require(is_error(connect_postgres(o,within(2s,source.get_token())),Errc::canceled),"pre-cancel connect");
    }
    void stall(const PostgresOptions& o)
    {
        const auto start=Control::Clock::now();
        require(is_error(connect_postgres(o,within(80ms)),Errc::timeout),"startup deadline");
        require(Control::Clock::now()-start<2s,"startup deadline bounded");
        std::stop_source stop;
        auto f=std::async(std::launch::async,[&]{return connect_postgres(o,within(3s,stop.get_token()));});
        std::this_thread::sleep_for(30ms); stop.request_stop();
        require(is_error(f.get(),Errc::canceled),"startup cancellation");
        auto invalid=o; invalid.hostaddr="127.0.0.1";
        require(is_error(connect_postgres(invalid),Errc::invalid_argument),"no unix TCP fallback");
        invalid=o; invalid.host="example.test"; invalid.hostaddr="not-an-ip";
        require(is_error(connect_postgres(invalid),Errc::invalid_argument),"numeric hostaddr required");
    }
    void real(const PostgresOptions& o,const std::string& ca,const std::string& password)
    {
        auto s=must(connect_postgres(o),"PostgreSQL Unix connect");
        must(s.execute("CREATE TABLE qxs_test_data(id BIGINT PRIMARY KEY,txt TEXT,b BYTEA,amount NUMERIC)"),"create data");
        const Blob blob{std::byte{0},std::byte{255},std::byte{42}};
        const std::string injection="x'; DROP TABLE qxs_test_data;--";
        const std::string number="12345678901234567890.12345678901234567890";
        const auto max=std::numeric_limits<std::int64_t>::max();
        auto insert=must(s.execute("INSERT INTO qxs_test_data VALUES($1,$2,$3,$4::numeric)",{max,injection,blob,number}),"bound insert");
        require(insert.affected==1,"affected count");
        auto values=must(s.execute("SELECT id,txt,b,amount FROM qxs_test_data WHERE id=$1",{max}),"roundtrip");
        require(values.values==std::vector<Row>{{std::to_string(max),injection,blob,number}},"exact bigint numeric bytea");
        auto empty=must(s.execute("SELECT $1::text,$2::bytea,$3::text",{nullptr,Blob{},std::string{}}),"NULL and empty");
        require(empty.values==std::vector<Row>{{nullptr,Blob{},std::string{}}},"NULL distinct");
        require(is_error(s.execute("SELECT $1::text",{std::string("a\0b",3)}),Errc::invalid_argument),"NUL text rejected");
        require(!s.execute("DELETE FROM qxs_test_data; SELECT 1"),"reject multi statement");
        require(scalar(must(s.execute("SELECT count(*) FROM qxs_test_data"),"row still present"))==Value(std::string("1")),"no delete");
        auto err=s.execute("INSERT INTO qxs_test_data(id) VALUES($1)",{max});
        require(is_error(err,Errc::constraint)&&std::string_view(err.error().sqlstate.data())=="23505","SQLSTATE unique violation");
        {
            auto tx=must(s.begin(),"rollback begin");
            must(tx.execute("INSERT INTO qxs_test_data(id) VALUES(1)"),"rollback insert");
        }
        require(scalar(must(s.execute("SELECT count(*) FROM qxs_test_data"),"rollback count"))==Value(std::string("1")),"RAII rollback");
        {
            auto tx=must(s.begin(),"failed begin");
            require(!tx.execute("INSERT INTO qxs_test_data(id) VALUES($1)",{max}),"constraint in tx");
            require(!tx.commit(),"aborted tx cannot commit");
            must(tx.rollback(),"rollback aborted");
        }
        {
            auto tx=must(s.begin(),"successful begin");
            must(tx.execute("INSERT INTO qxs_test_data(id) VALUES(2)"),"commit insert");
            must(tx.commit(),"commit data");
        }
        {
            auto tx=must(s.begin({},{.isolation=Isolation::serializable,.read_only=true}),"serializable read-only begin");
            require(scalar(must(tx.execute("SHOW transaction_isolation"),"isolation"))==Value(std::string("serializable")),"isolation active");
            require(!tx.execute("INSERT INTO qxs_test_data(id) VALUES(3)"),"server rejects read-only write");
            must(tx.rollback(),"rollback read-only");
        }
        std::vector<Migration> versions{{1,{"CREATE TABLE qxs_migration_test(id BIGINT PRIMARY KEY)","INVALID SYNTAX"}}};
        require(!migrate(s,"pg.test",versions),"broken migration");
        require(scalar(must(s.execute("SELECT to_regclass('public.qxs_migration_test')"),"rollback DDL"))==Value(nullptr),"DDL rollback");
        versions[0].statements.pop_back(); versions.push_back({2,{"ALTER TABLE qxs_migration_test ADD COLUMN payload TEXT"}});
        auto second=must(connect_postgres(o),"migration second");
        std::latch start(2);
        auto a=std::async(std::launch::async,[&]{start.arrive_and_wait();return migrate(s,"pg.test",versions);});
        auto b=std::async(std::launch::async,[&]{start.arrive_and_wait();return migrate(second,"pg.test",versions);});
        require(must(a.get(),"migration A")+must(b.get(),"migration B")==2,"advisory lock serialized");
        require(must(migrate(s,"pg.test",versions),"repeat migration")==0,"no repeat migrations");
        versions[0].statements[0]+=" ";
        require(is_error(migrate(s,"pg.test",versions),Errc::migration_mismatch),"migration checksum");
        auto p=must(Pool::create({1,4},[o](Control c){return connect_postgres(o,c);}),"PG pool");
        Value pid;
        {
            auto lease=must(p->acquire(),"first lease");
            pid=scalar(must(lease.execute("SELECT pg_backend_pid()"),"first pid"));
            must(lease.execute("SET application_name='dirty'"),"change session state");
            must(lease.execute("CREATE TEMP TABLE qxs_dirty(id INTEGER)"),"temporary table");
        }
        {
            auto lease=must(p->acquire(),"second lease");
            require(scalar(must(lease.execute("SELECT pg_backend_pid()"),"second pid"))==pid,"connection reused");
            require(scalar(must(lease.execute("SHOW application_name"),"reset settings"))==Value(o.application_name),"DISCARD ALL settings");
            require(scalar(must(lease.execute("SELECT to_regclass('pg_temp.qxs_dirty')"),"discard temp"))==Value(nullptr),"temp table removed");
            auto r=lease.execute("SELECT pg_sleep(2)",{},within(70ms));
            require(is_error(r,Errc::timeout)&&r.error().possibly_applied&&!lease.valid(),"deadline after dispatch");
        }
        require(p->statistics().total==0,"poisoned handle evicted");
        { auto lease=must(p->acquire(),"replace connection"); require(lease.valid(),"replacement valid"); }
        p->close(); must(p->wait_closed(),"pool shutdown");
        // Deferred constraint failure arrives at COMMIT, not at INSERT.
        must(s.execute("CREATE TABLE qxs_deferred(id BIGINT UNIQUE DEFERRABLE INITIALLY DEFERRED)"),"deferred schema");
        {
            auto lease=must(connect_postgres(o),"deferred connect");
            auto tx=must(lease.begin(),"deferred begin");
            must(tx.execute("INSERT INTO qxs_deferred VALUES(1),(1)"),"deferred insert");
            auto commit=tx.commit(); require(is_error(commit,Errc::constraint)&&!lease.valid(),"commit error invalidates handle");
        }
        require(scalar(must(s.execute("SELECT count(*) FROM qxs_deferred"),"verify failed commit"))==Value(std::string("0")),"no partial commit");
        auto bounded=o; bounded.limits.rows=2;
        auto l=must(connect_postgres(bounded),"bounded connect");
        require(is_error(l.execute("SELECT generate_series(1,10)"),Errc::limit)&&!l.valid(),"single row bound");
        auto tls=o; tls.host="qxslib-pg.test"; tls.hostaddr="127.0.0.1"; tls.ca_file=ca; tls.password=password;
        auto secure=must(connect_postgres(tls),"verified TLS connect");
        require(scalar(must(secure.execute("SELECT ssl FROM pg_stat_ssl WHERE pid=pg_backend_pid()"),"verify TLS"))==Value(std::string("t")),"TLS active");
        tls.host="wrong-pg.test";
        require(!connect_postgres(tls),"wrong certificate identity denied");
        tls.host="qxslib-pg.test"; tls.ca_file="/nonexistent-qxslib-ca.pem";
        require(!connect_postgres(tls),"missing CA denied");
    }
}
int main(int argc,char** argv)
{
    try
    {
        require(argc>=4,"postgres test arguments");
        PostgresOptions o; o.host=argv[2]; o.database="postgres"; o.user="qxslib";
        unsigned int port=0; const std::string_view raw(argv[3]);
        const auto parsed=std::from_chars(raw.data(),raw.data()+raw.size(),port);
        require(parsed.ec==std::errc{}&&parsed.ptr==raw.data()+raw.size()&&port>0&&port<=65535,"port");
        o.port=static_cast<std::uint16_t>(port); o.statement_timeout=5s;
        const std::string_view mode(argv[1]);
        if (mode=="wire") wire(o);
        else if (mode=="stall") stall(o);
        else if (mode=="real")
        {
            require(argc==5,"real args"); const char* password=std::getenv("QXS_TEST_PG_PASSWORD"); require(password!=nullptr,"test password");
            real(o,argv[4],password);
        }
        else throw std::runtime_error("unknown mode");
        std::cout<<"PostgreSQL "<<mode<<": OK\n"; return 0;
    }
    catch(const std::exception& e){std::cerr<<"PostgreSQL test failed: "<<e.what()<<'\n'; return 1;}
}
