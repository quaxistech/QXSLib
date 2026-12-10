#include "db_test_support.hpp"
#include <qxs/db/sqlite.hpp>
#include <qxs/db/journal.hpp>
#include <future>
#include <latch>
#include <sys/wait.h>
#include <spawn.h>
#include <array>

using namespace test;
using S=OperationState;
extern char** environ;
int main(int argc,char** argv)
{
    // В отдельном процессе SQLite handles создаются заново. Не выполняем
    // не-async-signal-safe C++/SQLite код между fork и exec после threads.
    if (argc==3 && std::string_view(argv[1])=="--crash")
    {
        try
        {
            auto s=must(open_sqlite({argv[2]}),"child open");
            const std::string hash(64,'a');
            must(Journal::reserve(s,"order-2",hash),"child reserve");
            require(must(Journal::transition(s,"order-2",hash,S::reserved,S::uncertain),"child claim"),"child permit");
            ::_exit(0);
        }
        catch (...) { ::_exit(1); }
    }
    try
    {
        const std::string hash(64,'a'), different(64,'b');
        TempDir dir; const SqliteOptions options{dir.path+"/journal.db"};
        {
            auto memory=must(open_sqlite({":memory:"}),"memory");
            require(!Journal::initialize(memory),"memory journal rejected");
            auto s=must(open_sqlite(options),"journal open");
            must(Journal::initialize(s),"journal schema");
            must(Journal::initialize(s),"journal schema idempotent");
            auto first=must(Journal::reserve(s,"order-1",hash),"reserve");
            require(first.inserted&&first.operation.state==S::reserved,"new reserved");
            auto duplicate=must(Journal::reserve(s,"order-1",hash),"duplicate reserve");
            require(!duplicate.inserted&&duplicate.operation.created_ms==first.operation.created_ms,"duplicate identity");
            require(is_error(Journal::reserve(s,"order-1",different),Errc::journal_conflict),"fingerprint conflict");
            require(!Journal::transition(s,"order-1",hash,S::reserved,S::confirmed),"illegal transition");
            require(!must(Journal::transition(s,"order-1",different,S::reserved,S::uncertain),"wrong fingerprint"),"wrong CAS");
            auto second=must(open_sqlite(options),"second journal connection");
            std::latch start(2);
            auto claim=[&](Session& lease){start.arrive_and_wait();return Journal::transition(lease,"order-1",hash,S::reserved,S::uncertain);};
            auto a=std::async(std::launch::async,[&]{return claim(s);});
            auto b=std::async(std::launch::async,[&]{return claim(second);});
            const bool x=must(a.get(),"claim A"),y=must(b.get(),"claim B");
            require(x!=y,"only one dispatch permit");
        }
        // Отдельный процесс завершается без destructors и checkpoint.
        // В отличие от raw fork + SQLite это безопасно после threads.
        pid_t child=0;
        std::string executable=std::filesystem::canonical("/proc/self/exe").string();
        std::string mode="--crash", db_path=options.path;
        std::array<char*,4> args{executable.data(),mode.data(),db_path.data(),nullptr};
        require(::posix_spawn(&child,executable.c_str(),nullptr,nullptr,args.data(),environ)==0,"posix_spawn");
        int status=0; require(::waitpid(child,&status,0)==child&&WIFEXITED(status)&&WEXITSTATUS(status)==0,"child result");
        auto s=must(open_sqlite(options),"journal restart");
        auto r=must(Journal::read(s,"order-2"),"read crash intent");
        require(r&&r->state==S::uncertain,"intent survived abrupt exit");
        auto page=must(Journal::uncertain(s,"",1),"first page");
        require(page.size()==1&&page[0].id=="order-1","keyset first page");
        page=must(Journal::uncertain(s,page[0].id,1),"second page");
        require(page.size()==1&&page[0].id=="order-2","keyset second page");
        require(!must(Journal::transition(s,"order-2",hash,S::reserved,S::uncertain),"duplicate after restart"),"no replay permission");
        require(must(Journal::transition(s,"order-1",hash,S::uncertain,S::confirmed),"confirm"),"confirm changed");
        require(must(Journal::transition(s,"order-2",hash,S::uncertain,S::rejected),"reject"),"reject changed");
        require(must(Journal::uncertain(s,"",100),"empty uncertainty").empty(),"all reconciled");
        require(!Journal::transition(s,"order-2",hash,S::rejected,S::reserved),"no terminal resurrection");
        std::cout<<"Journal: OK\n"; return 0;
    }
    catch(const std::exception& e){std::cerr<<"Journal failed: "<<e.what()<<'\n'; return 1;}
}
