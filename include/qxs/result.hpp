#pragma once

#include <qxs/error.hpp>
#include <expected>

namespace qxs
{
    // Псевдоним стандартного контейнера: либо T, либо код ошибки.
    // Result<void> используется для операций без возвращаемого значения.
    template <typename T>
    using Result = std::expected<T, std::error_code>;
}
