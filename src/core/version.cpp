// Подключаем публичный интерфейс библиотеки.
#include <qxs/version.hpp>


namespace qxs
{

    // Реализация функции получения версии.
    std::string_view version() noexcept
    {
        // QXS_LIB_VERSION передаётся компилятору
        // системой сборки CMake.
        //
        // Версия определяется в одном месте:
        // в корневом CMakeLists.txt.
        return QXS_LIB_VERSION;
    }

}
