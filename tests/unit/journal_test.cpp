#include "db_test_support.hpp"
#include <qxs/db/sqlite.hpp>
#include <qxs/db/journal.hpp>
#include <future>
#include <latch>
#include <sys/wait.h>
#include <spawn.h>
#include <array>

using namespace test;
using S = OperationState;
extern char** environ;

int main(int argc, char** argv)
{
    const std::string hash(64, 'a'), other(64, 'b');
    const Intent first{"order-1", hash, "account-A:order-1"};
    const Intent crashed{"order-2", hash, "account-A:order-2"};
    if (argc == 3 && std::string_view(argv[1]) == "--crash")
    {
        try
        {
            auto s = must(open_sqlite({argv[2]}), "child open");
            require(must(Journal::begin(s, crashed), "child begin").inserted, "child permit");
            ::_exit(0);
        }
        catch (...) { ::_exit(1); }
    }
    try
    {
        TempDir dir;
        const SqliteOptions options{dir.path + "/journal.db"};
        {
            auto memory = must(open_sqlite({":memory:"}), "memory");
            require(!Journal::initialize(memory), "memory journal rejected");
            auto s = must(open_sqlite(options), "journal open");
            must(Journal::initialize(s), "journal schema");
            must(Journal::initialize(s), "journal schema idempotent");
            auto reserved = must(Journal::reserve(s, first), "reserve");
            require(reserved.inserted && reserved.operation.state == S::reserved && reserved.operation.metadata == first.metadata, "new reserved");
            auto duplicate = must(Journal::reserve(s, first), "duplicate");
            require(!duplicate.inserted && duplicate.operation.created_ms == reserved.operation.created_ms, "duplicate identity");
            require(is_error(Journal::begin(s, {first.id, other, first.metadata}), Errc::journal_conflict), "fingerprint conflict");
            require(is_error(Journal::begin(s, {first.id, hash, "different"}), Errc::journal_conflict), "metadata conflict");
            require(!Journal::begin(s, {"oversize", hash, std::string(journal_metadata_limit + 1, 'x')}), "metadata limit");
            require(!Journal::transition(s, first.id, hash, S::reserved, S::confirmed), "illegal transition");
            require(!must(Journal::transition(s, first.id, other, S::reserved, S::uncertain), "wrong fingerprint"), "wrong CAS");
            auto second = must(open_sqlite(options), "second connection");
            std::latch start(2);
            auto claim = [&](Session& lease) { start.arrive_and_wait(); return Journal::transition(lease, first.id, hash, S::reserved, S::uncertain); };
            auto a = std::async(std::launch::async, [&] { return claim(s); });
            auto b = std::async(std::launch::async, [&] { return claim(second); });
            require(must(a.get(), "claim A") != must(b.get(), "claim B"), "single CAS permit");
            // Второй сценарий: direct begin выдаёт только одно разрешение.
            const Intent direct{"order-3", hash, "atomic metadata"};
            std::latch race(2);
            auto begin = [&](Session& lease) { race.arrive_and_wait(); return Journal::begin(lease, direct); };
            auto c = std::async(std::launch::async, [&] { return begin(s); });
            auto d = std::async(std::launch::async, [&] { return begin(second); });
            require(must(c.get(), "begin A").inserted != must(d.get(), "begin B").inserted, "single INSERT permit");
            require(must(Journal::transition(s, direct.id, hash, S::uncertain, S::not_sent), "not sent"), "not_sent transition");
            require(must(Journal::reserve(s, {"order-4", hash, "not claimed"}), "reserved recovery").inserted, "reserve recovery");
        }
        pid_t child = 0;
        std::string executable = std::filesystem::canonical("/proc/self/exe").string();
        std::string mode = "--crash", db_path = options.path;
        std::array<char*, 4> args{executable.data(), mode.data(), db_path.data(), nullptr};
        require(::posix_spawn(&child, executable.c_str(), nullptr, nullptr, args.data(), environ) == 0, "posix_spawn");
        int status = 0;
        require(::waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0, "child result");
        auto s = must(open_sqlite(options), "journal restart");
        auto r = must(Journal::read(s, crashed.id), "read crash intent");
        require(r && r->state == S::uncertain && r->metadata == crashed.metadata, "metadata survived abrupt exit");
        require(!must(Journal::begin(s, crashed), "duplicate after restart").inserted, "no replay");
        auto not_sent = must(Journal::read(s, "order-3"), "read terminal");
        require(not_sent && not_sent->state == S::not_sent, "not_sent survived restart");
        auto page = must(Journal::unresolved(s, "", 1), "first page");
        require(page.size() == 1 && page[0].id == first.id, "keyset first");
        page = must(Journal::unresolved(s, page[0].id, 1), "second page");
        require(page.size() == 1 && page[0].id == crashed.id, "keyset second");
        page = must(Journal::unresolved(s, page[0].id, 1), "third page");
        require(page.size() == 1 && page[0].id == "order-4" && page[0].state == S::reserved, "reserved included");
        require(must(Journal::transition(s, first.id, hash, S::uncertain, S::confirmed), "confirm"), "confirm changed");
        require(!Journal::transition(s, first.id, hash, S::confirmed, S::reserved), "no resurrection");
        const auto cutoff = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
        require(must(Journal::prune_terminal(s, cutoff, 1), "prune bounded") == 1, "one terminal removed");
        require(must(Journal::prune_terminal(s, cutoff, 100), "prune remainder") == 1, "second terminal removed");
        require(must(Journal::unresolved(s, "", 100), "unresolved preserved").size() == 2, "unresolved never pruned");
        require(!Journal::prune_terminal(s, cutoff + 1000000, 100), "future cutoff rejected");
        require(must(Journal::transition(s, "order-4", hash, S::reserved, S::not_sent), "reserved not sent"), "reserved finalized");
        std::cout << "Journal v2: OK\n";
        return 0;
    }
    catch (const std::exception& e) { std::cerr << "Journal failed: " << e.what() << '\n'; return 1; }
}
