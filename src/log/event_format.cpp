#include "event_format.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <variant>

namespace qxs::log_detail
{
    namespace
    {
        // ====================================================
        // Проверка ASCII-идентификаторов.
        // ====================================================

        // Намеренно не используем std::isalpha и std::isalnum.
        //
        // Их результат может зависеть от текущей locale.
        // Кроме того, при неправильном преобразовании
        // отрицательного char возможно undefined behavior.
        //
        // Идентификаторы нашего формата должны иметь одинаковую
        // семантику при любой локали операционной системы.
        [[nodiscard]]
        constexpr bool ascii_letter(char value) noexcept
        {
            return
                (value >= 'a' && value <= 'z') ||
                (value >= 'A' && value <= 'Z');
        }

        [[nodiscard]]
        constexpr bool ascii_digit(char value) noexcept
        {
            return value >= '0' && value <= '9';
        }

        // Имена служебных полей нельзя повторно использовать
        // в пользовательских диагностических полях.
        constexpr std::array<std::string_view, 10> reserved_names
        {
            "ts",
            "level",
            "component",
            "tid",
            "event",
            "message",
            "source_file",
            "source_line",
            "repeat_group",
            "repeat_suppressed"
        };

        [[nodiscard]]
        bool reserved_name(std::string_view value) noexcept
        {
            return std::ranges::find(
                reserved_names,
                value
            ) != reserved_names.end();
        }

        // ====================================================
        // Ограниченный буфер сериализации.
        //
        // Класс не создаёт собственный аллокатор.
        // Он использует обычный std::string и проверяет лимит
        // перед каждым увеличением размера.
        //
        // Это ограничивает логический размер payload,
        // но не является точным ограничением capacity()
        // или накладных расходов аллокатора.
        // ====================================================

        class BoundedWriter final
        {
        public:

            BoundedWriter(
                std::string& output,
                std::size_t limit
            ) noexcept
                : output_(output),
                  limit_(limit)
            {
            }

            [[nodiscard]]
            bool append(std::string_view value)
            {
                // Проверяем через вычитание, чтобы избежать
                // потенциального переполнения size_t при
                // сложении двух размеров.
                if (output_.size() > limit_ ||
                    value.size() > limit_ - output_.size())
                {
                    return false;
                }

                if (!value.empty())
                {
                    output_.append(value);
                }

                return true;
            }

            [[nodiscard]]
            bool character(char value)
            {
                if (output_.size() >= limit_)
                {
                    return false;
                }

                output_.push_back(value);

                return true;
            }

            // =================================================
            // Экранирование публичной строки.
            //
            // На выходе разрешены только печатные ASCII-байты.
            //
            // CR, LF, NUL, ESC, управляющие байты и байты
            // вне ASCII представляются через \xHH.
            //
            // Кавычки и обратная косая черта экранируются.
            //
            // Благодаря этому недоверенный текст не может
            // создавать новые строки или поддельные поля.
            //
            // UTF-8 сохраняется побайтно в обратимом виде.
            // Это не Unicode-нормализация.
            // =================================================

            [[nodiscard]]
            bool quoted(std::string_view value)
            {
                if (value.size() > log_max_text_bytes)
                {
                    return false;
                }

                if (!character('"'))
                {
                    return false;
                }

                constexpr std::string_view hex =
                    "0123456789ABCDEF";

                for (const char raw : value)
                {
                    // char на конкретной платформе может
                    // быть знаковым.
                    //
                    // Переводим байт в unsigned char перед
                    // числовыми сравнениями и сдвигами.
                    const auto byte =
                        static_cast<unsigned char>(raw);

                    if (raw == '"' || raw == '\\')
                    {
                        if (!character('\\') ||
                            !character(raw))
                        {
                            return false;
                        }
                    }
                    else if (byte >= 0x20 && byte <= 0x7E)
                    {
                        if (!character(raw))
                        {
                            return false;
                        }
                    }
                    else
                    {
                        const std::array<char, 4> escaped
                        {
                            '\\',
                            'x',
                            hex[byte >> 4U],
                            hex[byte & 0x0FU]
                        };

                        if (!append(
                            std::string_view(
                                escaped.data(),
                                escaped.size()
                            )))
                        {
                            return false;
                        }
                    }
                }

                return character('"');
            }

            // =================================================
            // Сериализация целых чисел.
            //
            // std::to_chars:
            //
            // - не зависит от locale;
            // - не выделяет динамическую память;
            // - не преобразует число в double;
            // - сохраняет точное целое значение.
            //
            // Шаблон позволяет одной функции работать
            // с int64_t, uint64_t и size_t.
            // =================================================

            template <typename Integer>
            [[nodiscard]]
            bool integer(Integer value)
            {
                std::array<char, 32> buffer{};

                const auto result = std::to_chars(
                    buffer.data(),
                    buffer.data() + buffer.size(),
                    value
                );

                if (result.ec != std::errc{})
                {
                    return false;
                }

                const auto length =
                    static_cast<std::size_t>(
                        result.ptr - buffer.data()
                    );

                return append(
                    std::string_view(buffer.data(), length)
                );
            }

        private:

            std::string& output_;

            std::size_t limit_;
        };

        // ====================================================
        // Сериализация std::variant.
        // ====================================================

        [[nodiscard]]
        bool append_value(
            BoundedWriter& writer,
            const LogValue& value
        )
        {
            // std::visit вызывает функцию для активной
            // альтернативы variant.
            //
            // if constexpr выполняет выбор ветви
            // во время компиляции.
            //
            // Например, для PublicText компилятор создаёт
            // специализацию с вызовом quoted(), а остальные
            // несовместимые ветви не компилирует.
            return std::visit(
                [&writer](const auto& item) -> bool
                {
                    using Type =
                        std::remove_cvref_t<decltype(item)>;

                    if constexpr (
                        std::is_same_v<Type, PublicText>)
                    {
                        return writer.quoted(item.value());
                    }
                    else if constexpr (
                        std::is_same_v<Type, Redacted>)
                    {
                        // Исходного секрета здесь нет.
                        return writer.append("<redacted>");
                    }
                    else if constexpr (
                        std::is_same_v<Type, bool>)
                    {
                        return writer.append(
                            item ? "true" : "false"
                        );
                    }
                    else
                    {
                        return writer.integer(item);
                    }
                },
                value
            );
        }

        // Возвращает только последнее имя файла.
        //
        // Не раскрываем абсолютный путь сборочной машины,
        // имя домашнего каталога или дерево репозитория.
        [[nodiscard]]
        std::string_view source_basename(
            std::source_location source
        ) noexcept
        {
            const std::string_view path = source.file_name();

            const auto position =
                path.find_last_of("/\\");

            if (position == std::string_view::npos)
            {
                return path;
            }

            return path.substr(position + 1);
        }
    }

    bool valid_identifier(std::string_view value) noexcept
    {
        if (value.empty() ||
            value.size() > log_max_identifier_bytes)
        {
            return false;
        }

        // Первый символ — буква либо подчёркивание.
        if (!ascii_letter(value.front()) &&
            value.front() != '_')
        {
            return false;
        }

        for (const char character : value)
        {
            if (!ascii_letter(character) &&
                !ascii_digit(character) &&
                character != '_' &&
                character != '-' &&
                character != '.')
            {
                return false;
            }
        }

        return true;
    }

    std::optional<std::string> format_event(
        std::string_view event,
        PublicText message,
        std::span<const LogField> fields,
        std::size_t max_payload_bytes,
        bool include_source,
        std::source_location source
    )
    {
        if (!valid_identifier(event) ||
            fields.size() > log_max_fields ||
            message.value().size() > log_max_text_bytes)
        {
            return std::nullopt;
        }

        // ====================================================
        // Проверка имён и дублирующихся полей.
        //
        // Максимум — 16 полей.
        //
        // При таком количестве простой попарный поиск
        // дубликатов требует максимум 120 сравнений.
        //
        // Отдельная hash table потребовала бы дополнительных
        // выделений памяти и усложнила горячий producer-путь.
        // ====================================================

        for (std::size_t index = 0;
             index < fields.size();
             ++index)
        {
            const auto& field = fields[index];

            if (!valid_identifier(field.name) ||
                reserved_name(field.name))
            {
                return std::nullopt;
            }

            if (field.value.valueless_by_exception())
            {
                return std::nullopt;
            }

            for (std::size_t previous = 0;
                 previous < index;
                 ++previous)
            {
                if (fields[previous].name == field.name)
                {
                    return std::nullopt;
                }
            }

            if (const auto* text =
                    std::get_if<PublicText>(&field.value))
            {
                if (text->value().size() > log_max_text_bytes)
                {
                    return std::nullopt;
                }
            }
        }

        std::string output;

        // Начинаем с умеренного резервирования.
        //
        // Не выделяем максимальный размер для каждого
        // короткого диагностического сообщения.
        output.reserve(
            std::min(max_payload_bytes, std::size_t{512})
        );

        BoundedWriter writer(output, max_payload_bytes);

        if (!writer.append("event=") ||
            !writer.append(event) ||
            !writer.append(" message=") ||
            !writer.quoted(message.value()))
        {
            return std::nullopt;
        }

        for (const auto& field : fields)
        {
            if (!writer.character(' ') ||
                !writer.append(field.name) ||
                !writer.character('=') ||
                !append_value(writer, field.value))
            {
                return std::nullopt;
            }
        }

        if (include_source)
        {
            const auto basename = source_basename(source);

            if (basename.size() > 128 ||
                !writer.append(" source_file=") ||
                !writer.quoted(basename) ||
                !writer.append(" source_line=") ||
                !writer.integer(source.line()))
            {
                return std::nullopt;
            }
        }

        // std::optional владеет возвращаемой строкой.
        // Она больше не зависит от времени жизни исходных
        // string_view и initializer_list.
        return output;
    }

    bool append_repeat_metadata(
        std::string& payload,
        std::size_t max_payload_bytes,
        std::size_t group,
        std::uint64_t suppressed
    )
    {
        BoundedWriter writer(payload, max_payload_bytes);

        return
            writer.append(" repeat_group=") &&
            writer.integer(group) &&
            writer.append(" repeat_suppressed=") &&
            writer.integer(suppressed);
    }
}
