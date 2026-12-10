#include <qxs/db/sqlite.hpp>

int main()
{
    // Реальная in-memory БД; consumer не добавляет sqlite3 link flags.
    auto db = qxs::db::open_sqlite({":memory:"});
    if (!db) return 1;
    auto result = db->execute("SELECT ?1", {std::int64_t{42}});
    if (!result || result->values.size()!=1 || result->values[0].size()!=1) return 2;
    return result->values[0][0] == qxs::db::Value(std::int64_t{42}) ? 0 : 3;
}
