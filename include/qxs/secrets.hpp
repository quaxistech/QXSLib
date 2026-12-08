#pragma once

#include <qxs/result.hpp>

#include <cstddef>
#include <filesystem>
#include <string>

namespace qxs
{
    // Абсолютный путь без symlink и компонентов . / ...
    // Файл принадлежит effective UID, не имеет группового/чужого доступа,
    // является обычным файлом с одной жёсткой ссылкой.
    // Содержимое возвращается без trim, декодирования и журналирования.
    [[nodiscard]] Result<std::string> read_secret_file(
        const std::filesystem::path& path, std::size_t max_bytes = 65536);
}
