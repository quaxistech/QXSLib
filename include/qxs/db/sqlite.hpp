#pragma once
#include <qxs/db/db.hpp>

namespace qxs::db
{
    struct SqliteOptions
    {
        // Только доверенный абсолютный путь либо :memory:. Файловая БД
        // должна находиться в каталоге effective UID с mode 0700. NOFOLLOW
        // не заменяет проверку владельцев всех родительских каталогов.
        std::string path;
        bool create = true;
        Limits limits{};
    };
    // WAL, synchronous=FULL, FK, defensive, trusted_schema=OFF.
    // Не ослабляет umask процесса, не включает extension loading.
    [[nodiscard]] Outcome<Session> open_sqlite(const SqliteOptions&, Control control = {});
}
