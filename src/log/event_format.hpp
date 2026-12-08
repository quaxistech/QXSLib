#pragma once

#include <qxs/log.hpp>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <source_location>
#include <span>
#include <string>
#include <string_view>

namespace qxs::log_detail
{
    // ========================================================
    // Внутренний интерфейс сериализации событий.
    //
    // Эти функции не работают с потоками, очередями и sinks.
    //
    // Их задача — превратить проверенные диагностические
    // данные в ограниченное однострочное представление.
    // ========================================================

    [[nodiscard]]
    bool valid_identifier(std::string_view value) noexcept;

    // Возвращает nullopt при нарушении контракта события.
    //
    // Ошибки выделения памяти могут распространяться
    // стандартными исключениями и обрабатываются Logger.
    [[nodiscard]]
    std::optional<std::string> format_event(
        std::string_view event,
        PublicText message,
        std::span<const LogField> fields,
        std::size_t max_payload_bytes,
        bool include_source,
        std::source_location source
    );

    // Дополняет уже сформированное событие информацией
    // о группе ограничения повторов.
    //
    // При превышении лимита возвращает false.
    // Незавершённое событие не передаётся backend.
    [[nodiscard]]
    bool append_repeat_metadata(
        std::string& payload,
        std::size_t max_payload_bytes,
        std::size_t group,
        std::uint64_t suppressed
    );
}
