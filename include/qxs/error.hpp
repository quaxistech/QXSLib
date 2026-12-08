#pragma once

#include <system_error>
#include <type_traits>

namespace qxs
{
    // Только общие ошибки, для которых нет достаточно точного std::errc.
    // Системные ошибки Linux сохраняем в исходной категории.
    enum class Errc
    {
        invalid_timestamp = 1,
        unsafe_file,
        size_limit_exceeded,
        durability_uncertain
    };

    [[nodiscard]] std::error_code make_error_code(Errc error) noexcept;
}

// Разрешаем стандартной библиотеке преобразовывать Errc в error_code.
// make_error_code будет найдена посредством ADL (по пространству имён qxs).
namespace std
{
    template <>
    struct is_error_code_enum<qxs::Errc> : true_type
    {
    };
}
