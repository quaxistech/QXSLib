#pragma once

#include <qxs/result.hpp>

#include <cstddef>
#include <filesystem>
#include <string>
#include <string_view>

namespace qxs
{
    // Для обычных файлов из доверенного дерева каталогов.
    // Последний компонент не может быть symlink; данные читаются как байты.
    [[nodiscard]] Result<std::string> read_file(
        const std::filesystem::path& path, std::size_t max_bytes);

    // Атомарно заменяет запись каталога на локальной FS. Новый файл имеет
    // права не шире 0600. Родительский каталог должен быть доверенным.
    // durability_uncertain означает: rename уже выполнен, fsync каталога нет.
    [[nodiscard]] Result<void> atomic_write_file(
        const std::filesystem::path& path, std::string_view data);
}
