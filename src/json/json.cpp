#include <qxs/json.hpp>
#include <qxs/filesystem.hpp>

// Для использования шаблонного SAX-парсера необходимы
// не только объявления, но и определения его методов.
//
// Поэтому подключаем basic_parser_impl.hpp,
// как предусмотрено документацией Boost.JSON.
#include <boost/json/basic_parser_impl.hpp>

#include <cmath>
#include <cstdint>
#include <limits>
#include <set>
#include <string>
#include <utility>
#include <vector>


namespace qxs
{
    namespace
    {
        // Псевдоним пространства имён.
        //
        // Позволяет использовать bj::value вместо boost::json::value
        // исключительно внутри данной единицы трансляции.
        namespace bj = boost::json;

        // Boost.JSON использует собственный тип error_code,
        // совместимый с механизмами Boost.System.
        using BoostError = boost::system::error_code;


        // ========================================================
        // Категория ошибок JSON.
        // ========================================================

        class JsonCategory final : public std::error_category
        {
        public:

            const char* name() const noexcept override
            {
                return "qxs.json";
            }


            std::string message(int value) const override
            {
                switch (static_cast<JsonErrc>(value))
                {
                    case JsonErrc::duplicate_key:
                        return "Duplicate JSON object key";

                    case JsonErrc::limit_exceeded:
                        return "JSON resource limit exceeded";

                    case JsonErrc::non_finite_number:
                        return "Non-finite JSON number";

                    case JsonErrc::expected_object:
                        return "JSON object expected";

                    case JsonErrc::missing_field:
                        return "Required configuration field missing";

                    case JsonErrc::unknown_field:
                        return "Unknown configuration field";

                    case JsonErrc::wrong_type:
                        return "Incorrect JSON value type";

                    case JsonErrc::out_of_range:
                        return "JSON value outside permitted range";
                }

                return "Unknown QXSLib JSON error";
            }
        };


        // ========================================================
        // Настройки парсера.
        // ========================================================

        bool valid_limits(const JsonLimits& limits) noexcept
        {
            // Даже вызывающему приложению не разрешаем устанавливать
            // произвольно большую глубину вложенности.
            //
            // Слишком глубокое дерево способно потребовать значительный
            // объём стека при обработке и уничтожении объектов.
            return limits.max_depth >= 1 &&
                   limits.max_depth <= 128;
        }


        bj::parse_options make_options(const JsonLimits& limits)
        {
            // Создаём стандартные настройки Boost.JSON.
            //
            // По умолчанию нестандартные расширения JSON запрещены.
            bj::parse_options options;

            options.max_depth = limits.max_depth;

            // Выбираем более точное преобразование дробных чисел
            // в представление double.
            //
            // Важно: precise не превращает double в точный
            // десятичный финансовый тип.
            options.numbers = bj::number_precision::precise;

            // Не включаем нестандартные расширения:
            //
            // - комментарии;
            // - завершающие запятые;
            // - некорректный Unicode;
            // - литералы NaN и Infinity.

            return options;
        }


        // ========================================================
        // SAX-обработчик дополнительных правил безопасности.
        // ========================================================

        // SAX — событийная модель обработки документа.
        //
        // Boost.JSON самостоятельно разбирает синтаксис JSON.
        // При обнаружении очередного элемента он вызывает
        // соответствующий метод нашего обработчика.
        //
        // Например:
        //
        //   {        -> on_object_begin()
        //   "name"   -> on_key()
        //   "QXS"    -> on_string()
        //   }        -> on_object_end()
        //
        // Наш обработчик не создаёт JSON-дерево.
        // Он проверяет ограничения и уникальность имён полей.
        class StrictHandler
        {
        public:

            // basic_parser требует наличия четырёх статических
            // констант с такими именами.
            //
            // Поскольку реальные ограничения задаются при вызове
            // функции, проверяем их динамически в callbacks.
            static constexpr std::size_t max_array_size =
                std::numeric_limits<std::size_t>::max();

            static constexpr std::size_t max_object_size =
                max_array_size;

            static constexpr std::size_t max_string_size =
                max_array_size;

            static constexpr std::size_t max_key_size =
                max_array_size;


            // Конструктор получает настройки текущего документа.
            //
            // Копируем небольшую структуру лимитов, чтобы обработчик
            // самостоятельно владел своими настройками.
            explicit StrictHandler(const JsonLimits& limits)
                : limits_{limits}
            {
            }


            // Возвращает точную причину остановки нашего обработчика.
            [[nodiscard]]
            std::error_code failure() const noexcept
            {
                return failure_;
            }


            // ====================================================
            // Начало и завершение документа.
            // ====================================================

            bool on_document_begin(BoostError&)
            {
                // Отдельных действий при начале документа не нужно.
                return true;
            }


            bool on_document_end(BoostError&)
            {
                return true;
            }


            // ====================================================
            // Обработка массивов.
            // ====================================================

            bool on_array_begin(BoostError& ec)
            {
                // Сам массив является одним JSON-значением.
                // Его содержимое будет посчитано отдельными событиями.
                return count_node(ec);
            }


            bool on_array_end(std::size_t, BoostError&)
            {
                return true;
            }


            // ====================================================
            // Обработка объектов.
            // ====================================================

            bool on_object_begin(BoostError& ec)
            {
                if (!count_node(ec))
                {
                    return false;
                }

                // Для каждого открытого объекта создаём собственное
                // множество уже встреченных ключей.
                //
                // emplace_back создаёт новый элемент непосредственно
                // внутри vector.
                //
                // Вложенные объекты получают отдельные множества,
                // поскольку одинаковые имена в разных объектах
                // не являются дубликатами.
                objects_.emplace_back();

                return true;
            }


            bool on_object_end(std::size_t, BoostError&)
            {
                // После завершения объекта его ключи больше
                // не нужны для обнаружения дубликатов.
                //
                // pop_back уничтожает последнее множество.
                objects_.pop_back();

                return true;
            }


            // ====================================================
            // Обработка имён полей.
            // ====================================================

            bool on_key_part(
                bj::string_view part,
                std::size_t total,
                BoostError& ec
            )
            {
                // Boost может передавать имя поля несколькими частями.
                //
                // Это особенно важно для длинных строк и строк,
                // содержащих escape-последовательности.
                //
                // part содержит декодированные байты.
                // total содержит общий размер разобранной части ключа.

                // Проверяем общий размер ключа.
                //
                // Дополнительно проверяем остаток доступного места
                // перед добавлением очередной части.
                //
                // key_.size() не превышает лимит, поскольку все
                // предыдущие добавления прошли такую же проверку.
                if (total > limits_.max_key_bytes ||
                    part.size() > limits_.max_key_bytes - key_.size())
                {
                    return stop(JsonErrc::limit_exceeded, ec);
                }

                // Не передаём потенциально пустой указатель
                // из пустого string_view в append().
                if (!part.empty())
                {
                    key_.append(part.data(), part.size());
                }

                return true;
            }


            bool on_key(
                bj::string_view part,
                std::size_t total,
                BoostError& ec
            )
            {
                // on_key вызывается для последней части имени.
                //
                // Используем уже реализованную обработку части,
                // чтобы не дублировать проверки длины.
                if (!on_key_part(part, total, ec))
                {
                    return false;
                }

                // std::set хранит уникальные значения.
                //
                // Метод insert возвращает std::pair:
                //
                // first  — итератор на элемент;
                // second — true, если произошла новая вставка.
                //
                // Если ключ уже существует, second будет false.
                //
                // std::move позволяет передать владение строкой
                // множеству без обязательного копирования её буфера.
                const bool inserted =
                    objects_.back().insert(std::move(key_)).second;

                // После перемещения строка остаётся корректным
                // объектом, но её содержимое не определено контрактом.
                //
                // Явно очищаем её перед обработкой следующего ключа.
                key_.clear();

                // Логическое ИЛИ использует short-circuit evaluation.
                //
                // Если inserted == true, функция stop не вызывается.
                return inserted ||
                       stop(JsonErrc::duplicate_key, ec);
            }


            // ====================================================
            // Обработка строковых значений.
            // ====================================================

            bool on_string_part(
                bj::string_view,
                std::size_t total,
                BoostError& ec
            )
            {
                // На первом проходе содержимое обычных строк
                // нам не требуется.
                //
                // Поэтому не создаём дополнительную копию строки,
                // а проверяем только её декодированный размер.
                return total <= limits_.max_string_bytes ||
                       stop(JsonErrc::limit_exceeded, ec);
            }


            bool on_string(
                bj::string_view part,
                std::size_t total,
                BoostError& ec
            )
            {
                // Проверяем последнюю часть строки.
                //
                // Только после успешной проверки учитываем
                // завершённую строку как одно JSON-значение.
                return on_string_part(part, total, ec) &&
                       count_node(ec);
            }


            // ====================================================
            // Обработка числовых значений.
            // ====================================================

            bool on_number_part(
                bj::string_view,
                BoostError&
            )
            {
                // Синтаксис числа проверяет сама Boost.JSON.
                //
                // Отдельные части числа не считаем узлами.
                return true;
            }


            bool on_int64(
                std::int64_t,
                bj::string_view,
                BoostError& ec
            )
            {
                return count_node(ec);
            }


            bool on_uint64(
                std::uint64_t,
                bj::string_view,
                BoostError& ec
            )
            {
                return count_node(ec);
            }


            bool on_double(
                double value,
                bj::string_view,
                BoostError& ec
            )
            {
                // Даже синтаксически допустимое число, например
                // 1e400, может оказаться слишком большим для double.
                //
                // std::isfinite возвращает false для:
                //
                // - положительной бесконечности;
                // - отрицательной бесконечности;
                // - NaN.
                //
                // Такие результаты не допускаем в нашем DOM.
                if (!std::isfinite(value))
                {
                    return stop(
                        JsonErrc::non_finite_number,
                        ec
                    );
                }

                return count_node(ec);
            }


            // ====================================================
            // Логические значения и null.
            // ====================================================

            bool on_bool(bool, BoostError& ec)
            {
                return count_node(ec);
            }


            bool on_null(BoostError& ec)
            {
                return count_node(ec);
            }


            // ====================================================
            // Обработка комментариев.
            // ====================================================

            // Эти методы обязательны по контракту basic_parser,
            // даже если комментарии отключены настройками.
            bool on_comment_part(
                bj::string_view,
                BoostError& ec
            )
            {
                ec = bj::error::syntax;

                return false;
            }


            bool on_comment(
                bj::string_view part,
                BoostError& ec
            )
            {
                return on_comment_part(part, ec);
            }


        private:

            // ====================================================
            // Внутренние вспомогательные операции.
            // ====================================================

            bool stop(JsonErrc error, BoostError& ec)
            {
                // Boost требует от обработчика установить
                // Boost.System error_code и вернуть false.
                //
                // Наши ошибки используют std::error_category.
                // Поэтому сохраняем точную причину отдельно,
                // а Boost сообщаем о необходимости остановки.
                failure_ = make_error_code(error);

                ec = bj::error::syntax;

                return false;
            }


            bool count_node(BoostError& ec)
            {
                // Проверяем лимит ДО увеличения счётчика.
                //
                // Это также исключает переполнение счётчика
                // при предельных значениях size_t.
                if (nodes_ >= limits_.max_nodes)
                {
                    return stop(
                        JsonErrc::limit_exceeded,
                        ec
                    );
                }

                ++nodes_;

                return true;
            }


            // ====================================================
            // Состояние обработчика.
            // ====================================================

            JsonLimits limits_;

            std::size_t nodes_ = 0;

            // vector используется как стек открытых JSON-объектов.
            //
            // Каждый элемент — множество ключей одного объекта.
            //
            // Используем std::set, а не unordered_set,
            // чтобы получить предсказуемую логарифмическую
            // сложность поиска и вставки.
            std::vector<std::set<std::string>> objects_;

            // Временный буфер текущего декодированного ключа.
            std::string key_;

            // Точная причина отклонения документа нашим обработчиком.
            std::error_code failure_;
        };


        // ========================================================
        // Преобразование ошибок Boost.JSON.
        // ========================================================

        std::error_code parse_error(const BoostError& ec)
        {
            // Унифицируем ошибки превышения ресурсных ограничений.
            //
            // Часть лимитов контролируется нашей библиотекой,
            // часть — непосредственно Boost.JSON.
            if (ec == bj::error::too_deep ||
                ec == bj::error::array_too_large ||
                ec == bj::error::object_too_large ||
                ec == bj::error::key_too_large ||
                ec == bj::error::string_too_large)
            {
                return make_error_code(
                    JsonErrc::limit_exceeded
                );
            }

            // Boost.System поддерживает преобразование
            // boost::system::error_code в std::error_code.
            //
            // Остальные исходные ошибки сохраняем,
            // а не заменяем одним общим "Invalid JSON".
            return static_cast<std::error_code>(ec);
        }

    }


    // ============================================================
    // Реализация публичной категории ошибок.
    // ============================================================

    std::error_code make_error_code(JsonErrc error) noexcept
    {
        // Единственный объект категории на весь срок
        // существования библиотеки.
        static const JsonCategory category;

        return {
            static_cast<int>(error),
            category
        };
    }


    // ============================================================
    // Строгий разбор JSON.
    // ============================================================

    Result<boost::json::value> parse_json(
        std::string_view text,
        const JsonLimits& limits
    )
    {
        // Сначала проверяем корректность самих настроек.
        if (!valid_limits(limits))
        {
            return std::unexpected(
                std::make_error_code(std::errc::invalid_argument)
            );
        }

        // Не запускаем парсер для документа,
        // превышающего допустимый размер.
        if (text.size() > limits.max_bytes)
        {
            return std::unexpected(
                make_error_code(JsonErrc::limit_exceeded)
            );
        }

        // Пустой string_view может содержать nullptr.
        // Не передаём такой указатель парсеру.
        if (text.empty())
        {
            return std::unexpected(
                parse_error(bj::error::incomplete)
            );
        }

        const auto options = make_options(limits);

        BoostError ec;

        // --------------------------------------------------------
        // Первый проход: SAX-валидация.
        // --------------------------------------------------------

        {
            // basic_parser — шаблонный класс.
            //
            // В качестве параметра передаём тип нашего обработчика.
            //
            // Дополнительный аргумент limits будет передан
            // конструктору StrictHandler.
            bj::basic_parser<StrictHandler> validator{
                options,
                limits
            };

            // Первый аргумент write_some — more.
            //
            // false означает, что весь документ уже находится
            // в переданном буфере и новых частей не будет.
            const auto used = validator.write_some(
                false,
                text.data(),
                text.size(),
                ec
            );

            // Сначала проверяем дополнительную ошибку QXSLib.
            //
            // Конструкция if с инициализатором позволяет создать
            // переменную, доступную только внутри этого if.
            if (const auto failure =
                    validator.handler().failure(); failure)
            {
                return std::unexpected(failure);
            }

            // Затем проверяем собственную ошибку Boost.JSON.
            if (ec)
            {
                return std::unexpected(
                    parse_error(ec)
                );
            }

            // Проверяем, что документ полностью завершён.
            if (!validator.done())
            {
                return std::unexpected(
                    parse_error(bj::error::incomplete)
                );
            }

            // Не разрешаем дополнительные данные после документа.
            //
            // Допустимые завершающие JSON-пробелы обрабатывает Boost.
            if (used != text.size())
            {
                return std::unexpected(
                    parse_error(bj::error::extra_data)
                );
            }

        } // Здесь уничтожается validator и освобождаются его ресурсы.


        // --------------------------------------------------------
        // Второй проход: построение DOM.
        // --------------------------------------------------------

        // DOM — Document Object Model.
        //
        // После проверки всех дополнительных ограничений
        // используем стандартный парсер Boost.JSON для построения
        // полноценного дерева значений.
        //
        // Временные множества первого прохода уже уничтожены.
        // Не держим одновременно оба набора структур в памяти.
        auto value = bj::parse(
            bj::string_view{text.data(), text.size()},
            ec,
            {},
            options
        );

        if (ec)
        {
            return std::unexpected(
                parse_error(ec)
            );
        }

        // Возвращаем готовое дерево.
        //
        // Вызывающий код получает владеющий объект,
        // не зависящий от исходного текстового буфера.
        return value;
    }


    // ============================================================
    // Загрузка JSON из файла.
    // ============================================================

    Result<boost::json::value> load_json(
        const std::filesystem::path& path,
        const JsonLimits& limits
    )
    {
        // Ошибочные настройки должны быть отклонены
        // ещё до выполнения файловых операций.
        if (!valid_limits(limits))
        {
            return std::unexpected(
                std::make_error_code(std::errc::invalid_argument)
            );
        }

        // Повторно используем компонент Filesystem.
        //
        // Не создаём здесь собственный механизм чтения файлов.
        const auto text = read_file(
            path,
            limits.max_bytes
        );

        // Сохраняем исходную файловую ошибку:
        //
        // - файл отсутствует;
        // - недостаточно прав;
        // - превышен размер;
        // - недопустимый тип файла.
        if (!text)
        {
            return std::unexpected(text.error());
        }

        // operator* у expected предоставляет содержащееся значение.
        //
        // Его использование безопасно после проверки результата.
        return parse_json(*text, limits);
    }

}
