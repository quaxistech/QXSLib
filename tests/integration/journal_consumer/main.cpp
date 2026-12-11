#include <qxs/db/sqlite.hpp>
#include <qxs/db/journal.hpp>
#include <cstdlib>
#include <filesystem>

int main()
{
    // Технический журнал требует настоящий файл, а не :memory:.
    char path[] = "/tmp/qxs-journal-consumer-XXXXXX";
    if (!::mkdtemp(path)) return 1;
    int rc = 2;
    {
        auto db = qxs::db::open_sqlite({std::string(path)+"/journal.db"});
        if (db && qxs::db::Journal::initialize(*db))
        {
            auto r = qxs::db::Journal::reserve(*db,{"consumer-check",std::string(64,'a'),"consumer"});
            if (r && r->inserted && r->operation.state==qxs::db::OperationState::reserved) rc=0;
        }
    }
    std::error_code ec;
    std::filesystem::remove_all(path,ec);
    return ec ? 3 : rc;
}
