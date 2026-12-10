#include "db_test_support.hpp"
#include <qxs/db/sqlite.hpp>
#include <atomic>
#include <future>
#include <thread>
#include <latch>
#include <limits>
#include <sys/stat.h>

using namespace test;
using namespace std::chrono_literals;

namespace
{
    void statements()
    {
        auto s=must(open_sqlite({":memory:"}),"open memory");
        must(s.execute("CREATE TABLE t(id INTEGER PRIMARY KEY,txt TEXT,b BLOB,n INTEGER,r REAL) STRICT"),"create");
        const std::string text="a' ; DROP TABLE t; --";
        const Blob blob{std::byte{0},std::byte{255},std::byte{42}};
        const auto maximum=std::numeric_limits<std::int64_t>::max();
        auto inserted=must(s.execute("INSERT INTO t VALUES(?1,?2,?3,?4,?5)",{std::int64_t{1},text,blob,maximum,1.25}),"bind");
        require(inserted.affected==1,"insert affected");
        auto r=must(s.execute("SELECT txt,b,n,r FROM t WHERE id=?1",{std::int64_t{1}}),"read");
        require(r.values==std::vector<Row>{{text,blob,maximum,1.25}},"roundtrip values");
        auto empty=must(s.execute("SELECT ?1,?2,?3,?4",{nullptr,Blob{},std::string{},std::string("a\0b",3)}),"empty values");
        require(empty.values==std::vector<Row>{{nullptr,Blob{},std::string{},std::string("a\0b",3)}},"null vs empty");
        require(!s.execute("DELETE FROM t; SELECT 1"),"reject multi statement before deletion");
        require(scalar(must(s.execute("SELECT count(*) FROM t"),"count"))==Value(std::int64_t{1}),"multi did not delete");
        require(!s.execute("SELECT ?1"),"missing parameter");
        require(!s.execute("SELECT 1",{std::int64_t{1}}),"extra parameter");
        require(!s.execute(std::string("SELECT 1\0DROP TABLE t",21)),"NUL SQL");
        require(!s.execute("PRAGMA foreign_keys=OFF"),"deny pragma");
        require(!s.execute("ATTACH ':memory:' AS x"),"deny attach");
        require(!s.execute("BEGIN"),"deny raw transaction");
        require(!s.execute("SELECT ?1",{std::numeric_limits<double>::infinity()}),"deny nonfinite");
        const auto before=Control::Clock::now();
        auto timeout=s.execute("WITH RECURSIVE n(i) AS (VALUES(0) UNION ALL SELECT i+1 FROM n WHERE i<1000000000) SELECT sum(i) FROM n",{},within(30ms));
        require(is_error(timeout,Errc::timeout),"progress deadline");
        require(Control::Clock::now()-before<2s,"deadline bounded");
        require(s.valid(),"sqlite remains usable after read interruption");
        std::stop_source stop; stop.request_stop();
        require(is_error(s.execute("SELECT 1",{},within(2s,stop.get_token())),Errc::canceled),"pre-cancel");
        SqliteOptions small{":memory:"}; small.limits.rows=2;
        auto limited=must(open_sqlite(small),"open limited");
        require(is_error(limited.execute("SELECT 1 UNION ALL SELECT 2 UNION ALL SELECT 3"),Errc::limit),"row limit");
        small.limits.result_bytes=1024;
        auto bytes=must(open_sqlite(small),"open bytes limited");
        require(is_error(bytes.execute("SELECT zeroblob(2048)"),Errc::limit),"result bytes limit");
    }
    void transactions()
    {
        auto s=must(open_sqlite({":memory:"}),"transaction db");
        must(s.execute("CREATE TABLE parent(id INTEGER PRIMARY KEY)"),"parent");
        must(s.execute("CREATE TABLE child(id INTEGER REFERENCES parent(id))"),"child");
        {
            auto tx=must(s.begin({},{.sqlite_immediate=true}),"begin rollback");
            must(tx.execute("INSERT INTO parent VALUES(1)"),"insert rollback");
            require(!s.execute("SELECT 1"),"outside transaction forbidden");
            require(!s.begin(),"nested begin forbidden");
        }
        require(scalar(must(s.execute("SELECT count(*) FROM parent"),"rollback count"))==Value(std::int64_t{0}),"RAII rollback");
        {
            auto tx=must(s.begin(),"begin commit");
            must(tx.execute("INSERT INTO parent VALUES(1)"),"insert commit");
            must(tx.commit(),"commit");
        }
        {
            auto tx=must(s.begin(),"begin constraint");
            auto error=tx.execute("INSERT INTO child VALUES(2)");
            require(is_error(error,Errc::constraint)&&error.error().native_code!=0,"FK and extended error");
            require(!tx.commit(),"failed transaction cannot commit");
            must(tx.rollback(),"explicit rollback");
        }
        require(scalar(must(s.execute("SELECT count(*) FROM parent"),"commit count"))==Value(std::int64_t{1}),"commit persisted");
        {
            auto tx=must(s.begin({},{.read_only=true}),"read-only begin");
            must(tx.execute("SELECT * FROM parent"),"read-only select");
            require(!tx.execute("INSERT INTO parent VALUES(2)"),"read-only write forbidden");
            must(tx.rollback(),"read-only rollback");
        }
    }
    void migrations(const SqliteOptions& o)
    {
        auto s=must(open_sqlite(o),"open migrations");
        std::vector<Migration> versions{{1,{"CREATE TABLE sample(id INTEGER PRIMARY KEY)","BROKEN STATEMENT"}}};
        require(!migrate(s,"sample",versions),"broken migration fails");
        require(scalar(must(s.execute("SELECT count(*) FROM sqlite_master WHERE name='sample'"),"rollback schema"))==Value(std::int64_t{0}),"DDL rollback");
        versions[0].statements.pop_back();
        versions.push_back({2,{"ALTER TABLE sample ADD COLUMN value TEXT"}});
        // Два независимых соединения конкурентно применяют тот же набор.
        auto second=must(open_sqlite(o),"second migration connection");
        std::latch start(2);
        auto a=std::async(std::launch::async,[&]{ start.arrive_and_wait(); return migrate(s,"sample",versions); });
        auto b=std::async(std::launch::async,[&]{ start.arrive_and_wait(); return migrate(second,"sample",versions); });
        require(must(a.get(),"migration A")+must(b.get(),"migration B")==2,"serialized migrations");
        require(must(migrate(s,"sample",versions),"repeat migrations")==0,"no replay");
        auto changed=versions; changed[0].statements[0]+=" ";
        require(is_error(migrate(s,"sample",changed),Errc::migration_mismatch),"checksum mismatch");
        require(is_error(migrate(s,"sample",std::span<const Migration>(versions).first(1)),Errc::migration_mismatch),"downgrade denied");
        require(!migrate(s,"bad scope",versions),"invalid scope");
    }
    void pool(const SqliteOptions& o)
    {
        auto p=must(Pool::create({1,1},[o](Control c){return open_sqlite(o,c);}),"pool");
        auto s=must(p->acquire(),"acquire");
        must(s.execute("CREATE TABLE IF NOT EXISTS counter(v INTEGER)"),"counter");
        std::stop_source stop;
        auto waiter=std::async(std::launch::async,[&]{ return p->acquire(within(3s,stop.get_token())); });
        const auto until=Control::Clock::now()+2s;
        while (p->statistics().waiting!=1 && Control::Clock::now()<until) std::this_thread::yield();
        require(p->statistics().waiting==1,"waiter registered");
        require(is_error(p->acquire(within(200ms)),Errc::pool_full),"waiter limit");
        stop.request_stop();
        require(is_error(waiter.get(),Errc::canceled),"waiter cancel");
        require(is_error(p->acquire(within(20ms)),Errc::timeout),"pool deadline");
        {
            auto tx=must(s.begin(),"lease transaction");
            must(tx.execute("INSERT INTO counter VALUES(7)"),"lease insert");
            // Уничтожение исходного Session не возвращает handle в пул,
            // пока Transaction продолжает им владеть.
            { auto moved=std::move(s); }
            require(p->statistics().leased==1,"transaction owns lease");
            require(is_error(p->acquire(within(20ms)),Errc::timeout),"no early reuse");
            must(tx.commit(),"lease commit");
        }
        require(p->statistics().idle==1 && p->statistics().leased==0,"idle recycle");
        {
            auto held=must(p->acquire(),"reacquire");
            require(scalar(must(held.execute("SELECT v FROM counter"),"lease persisted"))==Value(std::int64_t{7}),"recycled handle");
            p->close();
            require(is_error(p->acquire(),Errc::pool_closed),"closed rejects");
            require(is_error(p->wait_closed(within(20ms)),Errc::timeout),"drain waits lease");
        }
        must(p->wait_closed(),"drain done");
        require(p->statistics().total==0,"all closed");

        auto concurrent=must(Pool::create({2,8},[o](Control c){return open_sqlite(o,c);}),"concurrent pool");
        auto work=[&]{
            for(int i=0;i<30;++i)
            {
                auto lease=must(concurrent->acquire(),"concurrent acquire");
                auto tx=must(lease.begin({},{.sqlite_immediate=true}),"concurrent begin");
                must(tx.execute("UPDATE counter SET v=v+1"),"concurrent increment");
                must(tx.commit(),"concurrent commit");
            }
        };
        auto f1=std::async(std::launch::async,work),f2=std::async(std::launch::async,work),f3=std::async(std::launch::async,work);
        f1.get(); f2.get(); f3.get();
        auto check_lease=must(concurrent->acquire(),"check counter");
        require(scalar(must(check_lease.execute("SELECT v FROM counter"),"final counter"))==Value(std::int64_t{97}),"no lost updates");
    }
    void closing_factory(const SqliteOptions& o)
    {
        // Детерминированная гонка close() с незавершённым factory.
        std::promise<void> entered, proceed;
        auto gate=proceed.get_future().share();
        auto p=must(Pool::create({1,1},[&](Control c){entered.set_value(); gate.wait(); return open_sqlite(o,c);}),"factory pool");
        auto lease=std::async(std::launch::async,[&]{return p->acquire();});
        entered.get_future().wait();
        p->close();
        const bool still_live=is_error(p->wait_closed(within(20ms)),Errc::timeout);
        proceed.set_value();
        require(still_live,"close tracks opening handle");
        require(is_error(lease.get(),Errc::pool_closed),"close prevents publication");
        must(p->wait_closed(),"factory drained");
        require(p->statistics().total==0,"no lost admission slot");
    }
    void busy_and_path(const SqliteOptions& o,const TempDir& dir)
    {
        auto a=must(open_sqlite(o),"busy A"),b=must(open_sqlite(o),"busy B");
        auto tx=must(a.begin({},{.sqlite_immediate=true}),"hold writer");
        require(is_error(b.begin(within(30ms),{.sqlite_immediate=true}),Errc::timeout),"busy respects deadline");
        std::stop_source stop;
        auto f=std::async(std::launch::async,[&]{return b.begin(within(2s,stop.get_token()),{.sqlite_immediate=true});});
        std::this_thread::sleep_for(20ms); stop.request_stop();
        require(is_error(f.get(),Errc::canceled),"busy cancellation");
        must(tx.rollback(),"release writer");
        require(bool(b.begin({},{.sqlite_immediate=true})),"busy connection usable");
        const std::string link=dir.path+"/link.db";
        require(::symlink(o.path.c_str(),link.c_str())==0,"symlink setup");
        require(!open_sqlite({link}),"reject symlink");
        require(!open_sqlite({"relative.db"}),"reject relative path");
        require(!open_sqlite({dir.path+"/absent.db",false}),"must exist");
        require(::chmod(dir.path.c_str(),0755)==0,"make public dir");
        auto rejected=open_sqlite(o);
        require(::chmod(dir.path.c_str(),0700)==0,"restore private dir");
        require(!rejected,"public parent rejected");
        const std::string alias=dir.path+"/alias.db";
        require(::link(o.path.c_str(),alias.c_str())==0,"hardlink setup");
        auto linked=open_sqlite(o);
        require(::unlink(alias.c_str())==0,"hardlink cleanup");
        require(!linked,"hardlinked database rejected");
    }
}
int main()
{
    try
    {
        statements(); transactions();
        TempDir dir; const SqliteOptions o{dir.path+"/test.db"};
        migrations(o); pool(o); closing_factory(o); busy_and_path(o,dir);
        std::cout << "SQLite: OK\n"; return 0;
    }
    catch(const std::exception& e){ std::cerr<<"SQLite failed: "<<e.what()<<'\n'; return 1; }
}
