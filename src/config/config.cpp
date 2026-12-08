#include <qxs/config.hpp>

#include <cmath>
#include <set>
#include <utility>


namespace qxs
{
    namespace
    {
        namespace bj = boost::json;


        // ========================================================
        // Проверка типа корневого значения конфигурации.
        // ========================================================

        Result<bj::object> require_object(
            Result<bj::value> parsed
        )
        {
            // Передаём исходную ошибку разбора,
            // если JSON не удалось получить.
            if (!parsed)
            {
                return std::unexpected(parsed.error());
            }

            // if_object() — невыбрасывающий исключение
            // способ проверки типа JSON-значения.
            //
            // Возвращает указатель на объект или nullptr.
            if (auto* object = parsed->if_object())
            {
                // Перемещаем объект из содержащего его value.
                //
                // parsed всё ещё существует, поэтому указатель
                // object действителен в момент перемещения.
                //
                // Возвращаемый объект самостоятельно владеет
                // своим содержимым.
                return std::move(*object);
            }

            // Конфигурация должна иметь объект
            // в качестве корневого значения.
            return std::unexpected(
                make_error_code(JsonErrc::expected_object)
            );
        }


        // ========================================================
        // Проверка соответствия типа.
        // ========================================================

        bool matches_type(
            const bj::value& value,
            FieldType type
        )
        {
            // Используем стандартные проверки типов Boost.JSON.
            //
            // Не преобразуем значения между типами автоматически.
            switch (type)
            {
                case FieldType::any:

                    // Приложение явно разрешило любой тип.
                    return true;


                case FieldType::null_value:

                    return value.is_null();


                case FieldType::boolean:

                    return value.is_bool();


                case FieldType::integer:

                    // Boost.JSON различает signed и unsigned.
                    // Для общего целочисленного поля допустимы оба.
                    return value.is_int64() ||
                           value.is_uint64();


                case FieldType::number:

                    // Числовое поле может содержать целое
                    // или конечное число с плавающей точкой.
                    //
                    // Проверяем isfinite дополнительно,
                    // потому что приложение могло создать DOM
                    // программно, минуя parse_json().
                    return value.is_int64() ||
                           value.is_uint64() ||
                           (
                               value.is_double() &&
                               std::isfinite(value.as_double())
                           );


                case FieldType::string:

                    return value.is_string();


                case FieldType::array:

                    return value.is_array();


                case FieldType::object:

                    return value.is_object();
            }

            // Защита от некорректного значения перечисления,
            // полученного, например, через static_cast.
            return false;
        }


        // ========================================================
        // Создание диагностического результата.
        // ========================================================

        std::unexpected<FieldIssue> field_error(
            std::error_code code,
            std::string_view field
        )
        {
            // Создаём структуру ошибки и оборачиваем её
            // в стандартный std::unexpected.
            //
            // Имя поля копируем во владеющую строку.
            return std::unexpected(
                FieldIssue{
                    code,
                    std::string{field}
                }
            );
        }


        // ========================================================
        // Общий шаблон безопасного преобразования целых чисел.
        // ========================================================

        // typename T обозначает тип, который будет подставлен
        // компилятором при конкретном использовании шаблона.
        //
        // В нашем случае шаблон используется только для:
        //
        // - std::int64_t;
        // - std::uint64_t.
        //
        // Поэтому нет необходимости дублировать одинаковый алгоритм
        // в двух отдельных функциях.
        template <typename T>
        Result<T> convert_integer(
            const bj::value& value,
            T minimum,
            T maximum
        )
        {
            // Сначала проверяем корректность диапазона.
            if (minimum > maximum)
            {
                return std::unexpected(
                    std::make_error_code(
                        std::errc::invalid_argument
                    )
                );
            }

            // Инициализируем переменную значением по умолчанию.
            T number{};

            // ----------------------------------------------------
            // Знаковое исходное значение.
            // ----------------------------------------------------

            if (const auto* signed_number = value.if_int64())
            {
                // std::in_range<T>() проверяет, представимо ли
                // исходное целое число в целевом типе T.
                //
                // При этом корректно учитывается знаковость типов.
                //
                // Например:
                //
                // std::in_range<uint64_t>(-1) == false
                //
                // Это безопаснее ручных сравнений между
                // знаковыми и беззнаковыми числами.
                if (!std::in_range<T>(*signed_number))
                {
                    return std::unexpected(
                        make_error_code(JsonErrc::out_of_range)
                    );
                }

                // Преобразование выполняем только после проверки.
                number = static_cast<T>(*signed_number);
            }


            // ----------------------------------------------------
            // Беззнаковое исходное значение.
            // ----------------------------------------------------

            else if (const auto* unsigned_number = value.if_uint64())
            {
                // Проверяем, что значение помещается в T.
                //
                // Например, UINT64_MAX не может быть преобразован
                // в int64_t без потери исходного значения.
                if (!std::in_range<T>(*unsigned_number))
                {
                    return std::unexpected(
                        make_error_code(JsonErrc::out_of_range)
                    );
                }

                number = static_cast<T>(*unsigned_number);
            }


            // ----------------------------------------------------
            // Все остальные типы запрещены.
            // ----------------------------------------------------

            else
            {
                // Не преобразуем double, bool или строку.
                return std::unexpected(
                    make_error_code(JsonErrc::wrong_type)
                );
            }


            // ----------------------------------------------------
            // Проверка диапазона, заданного приложением.
            // ----------------------------------------------------

            // Представимость в типе ещё не означает,
            // что число допустимо для конкретного параметра.
            //
            // Например, 70000 помещается в uint64_t,
            // но недопустимо в качестве TCP-порта.
            if (number < minimum ||
                number > maximum)
            {
                return std::unexpected(
                    make_error_code(JsonErrc::out_of_range)
                );
            }

            return number;
        }

    }


    // ============================================================
    // Разбор конфигурации из текста.
    // ============================================================

    Result<boost::json::object> parse_config(
        std::string_view text,
        const JsonLimits& limits
    )
    {
        // Повторно используем строгий JSON-парсер.
        //
        // Единственное дополнительное требование на данном этапе —
        // корневое значение должно быть объектом.
        return require_object(
            parse_json(text, limits)
        );
    }


    // ============================================================
    // Загрузка конфигурации из файла.
    // ============================================================

    Result<boost::json::object> load_config(
        const std::filesystem::path& path,
        const JsonLimits& limits
    )
    {
        // Повторно используем весь уже готовый файловый
        // и JSON-контур QXSLib.
        return require_object(
            load_json(path, limits)
        );
    }


    // ============================================================
    // Проверка структуры конфигурации.
    // ============================================================

    std::expected<void, FieldIssue> validate_fields(
        const boost::json::object& object,
        std::span<const FieldRule> rules
    )
    {
        // --------------------------------------------------------
        // 1. Проверяем корректность самой схемы.
        // --------------------------------------------------------

        // Создаём индекс имён разрешённых полей.
        //
        // std::set<std::string_view> не копирует содержимое строк.
        //
        // string_view действительны до завершения функции,
        // поскольку вызывающий код обязан сохранять схему
        // неизменной во время проверки.
        std::set<std::string_view> index;

        for (const auto& rule : rules)
        {
            // Проверяем, что тип входит в допустимое перечисление.
            //
            // Одновременно обнаруживаем повторение имени
            // в самой схеме.
            if (rule.type < FieldType::any ||
                rule.type > FieldType::object ||
                !index.insert(rule.name).second)
            {
                return field_error(
                    std::make_error_code(
                        std::errc::invalid_argument
                    ),
                    rule.name
                );
            }
        }


        // --------------------------------------------------------
        // 2. Проверяем обязательные поля и типы значений.
        // --------------------------------------------------------

        for (const auto& rule : rules)
        {
            // Boost.JSON использует собственный совместимый
            // тип строкового представления.
            //
            // Передаём указатель и точную длину строки.
            //
            // Для пустого имени используем корректный указатель
            // на пустую C-строку.
            const bj::string_view key{
                rule.name.empty() ? "" : rule.name.data(),
                rule.name.size()
            };

            // if_contains возвращает указатель на значение
            // либо nullptr, если поле отсутствует.
            //
            // В отличие от operator[], не добавляет новый элемент
            // в JSON-объект.
            const auto* value = object.if_contains(key);

            if (!value)
            {
                // Отсутствие обязательного поля — ошибка.
                if (rule.required)
                {
                    return field_error(
                        make_error_code(JsonErrc::missing_field),
                        rule.name
                    );
                }

                // Необязательное поле отсутствует.
                // Переходим к следующему правилу.
                continue;
            }

            // Поле существует.
            // Проверяем его фактический тип.
            if (!matches_type(*value, rule.type))
            {
                return field_error(
                    make_error_code(JsonErrc::wrong_type),
                    rule.name
                );
            }
        }


        // --------------------------------------------------------
        // 3. Обнаруживаем неизвестные поля.
        // --------------------------------------------------------

        // Теперь обходим фактическое содержимое JSON-объекта.
        //
        // Каждое найденное имя должно присутствовать
        // в индексе разрешённых полей.
        for (const auto& entry : object)
        {
            const std::string_view name{
                entry.key().data(),
                entry.key().size()
            };

            // contains появился у стандартных ассоциативных
            // контейнеров в C++20.
            //
            // Возвращает true, если элемент существует.
            if (!index.contains(name))
            {
                return field_error(
                    make_error_code(JsonErrc::unknown_field),
                    name
                );
            }
        }


        // --------------------------------------------------------
        // 4. Все проверки успешно пройдены.
        // --------------------------------------------------------

        // Для std::expected<void, FieldIssue> пустая инициализация
        // означает успешный результат без возвращаемого значения.
        return {};
    }


    // ============================================================
    // Получение знакового целого числа.
    // ============================================================

    Result<std::int64_t> integer_as_int64(
        const boost::json::value& value,
        std::int64_t minimum,
        std::int64_t maximum
    )
    {
        // Компилятор автоматически определит T как int64_t
        // по типам minimum и maximum.
        return convert_integer(
            value,
            minimum,
            maximum
        );
    }


    // ============================================================
    // Получение беззнакового целого числа.
    // ============================================================

    Result<std::uint64_t> integer_as_uint64(
        const boost::json::value& value,
        std::uint64_t minimum,
        std::uint64_t maximum
    )
    {
        // Здесь компилятор создаст специализацию того же алгоритма
        // для uint64_t.
        return convert_integer(
            value,
            minimum,
            maximum
        );
    }

}
