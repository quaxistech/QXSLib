// Подключаем библиотеку через публичный интерфейс.
#include <qxs/version.hpp>

// Стандартные коды завершения программы.
#include <cstdlib>

// Стандартные потоки вывода.
#include <iostream>


int main()
{
    // Вызываем функцию из статической библиотеки.
    const auto version = qxs::version();

    // Проверяем, что библиотека вернула версию.
    if (version.empty())
    {
        std::cerr << "Missing library version\n";

        return EXIT_FAILURE;
    }

    // Выводим результат успешного подключения.
    std::cout
        << "QXSLib "
        << version
        << '\n';

    return EXIT_SUCCESS;
}
