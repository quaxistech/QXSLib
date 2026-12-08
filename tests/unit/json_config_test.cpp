#include <qxs/config.hpp>
#include <qxs/json.hpp>

#include <array>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>

#include <sys/stat.h>
#include <unistd.h>


namespace
{
    namespace fs = std::filesystem;
    namespace bj = boost::json;

    using qxs::JsonErrc;


    // ============================================================
    // Вспомогательные проверки.
    // ============================================================

    // В отличие от assert, эта функция продолжает работать
    // в оптимизированной Release-сборке.
    void check(
        bool condition,
        std::string_view message
    )
    {
        if (!condition)
        {
            throw std::runtime_error(
                std::string{message}
            );
        }
    }


    // Шаблон позволяет проверять Result с любым типом значения
    // и разными перечислениями ошибок.
    //
    // T — тип успешного результата.
    // E — тип ожидаемой ошибки.
    //
    // Например, JsonErrc или std::errc.
    template <typename T, typename E>
    void check_error(
        const qxs::Result<T>& result,
        E code,
        std::string_view message
    )
    {
        check(
            !result && result.error() == code,
            message
        );
    }


    // ============================================================
    // Проверки обычного JSON.
    // ============================================================

    void test_json()
    {
        // Raw string literal: R"(...)".
        //
        // Позволяет записывать JSON непосредственно в C++,
        // не экранируя каждую двойную кавычку.
        const auto doc = qxs::parse_json(
            R"({"name":"QXS","active":true,"items":[1,null,{"x":2}]})"
        );

        check(
            doc && doc->is_object(),
            "valid JSON object"
        );

        const auto& object = doc->as_object();

        check(
            object.at("name").as_string() == "QXS",
            "string value"
        );

        check(
            object.at("active").as_bool(),
            "boolean value"
        );

        check(
            object.at("items").as_array().size() == 3,
            "array value"
        );


        // --------------------------------------------------------
        // Допустимые корневые значения и пробелы.
        // --------------------------------------------------------

        check(
            qxs::parse_json(" \t null \r\n").has_value(),
            "valid trailing whitespace"
        );

        check(
            qxs::parse_json("42").has_value(),
            "scalar root"
        );

        check(
            qxs::parse_json("[]").has_value(),
            "array root"
        );


        // --------------------------------------------------------
        // Одинаковые ключи разных объектов допустимы.
        // --------------------------------------------------------

        check(
            qxs::parse_json(
                R"({"a":{"x":1},"b":{"x":2}})"
            ).has_value(),
            "independent keys"
        );

        check(
            qxs::parse_json(
                R"({"x":[{"x":1},{"x":2}]})"
            ).has_value(),
            "objects in arrays"
        );

        check(
            qxs::parse_json(
                R"({"":"empty", "\u0000":"nul"})"
            ).has_value(),
            "distinct empty and NUL key"
        );


        // --------------------------------------------------------
        // Проверка дублирующихся ключей.
        // --------------------------------------------------------

        // Проверяем простые, вложенные и экранированные ключи.
        //
        // Включая пустые имена, нулевые байты
        // и Unicode surrogate pairs.
        for (const auto* text :
        {
            R"({"a":1,"a":2})",
            R"({"a":1,"\u0061":2})",
            R"({"x":[{"a":1,"a":2}]})",
            R"({"":0,"":1})",
            R"({"a\u0000b":1,"a\u0000b":2})",
            R"({"😀":1,"\uD83D\uDE00":2})"
        })
        {
            check_error(
                qxs::parse_json(text),
                JsonErrc::duplicate_key,
                "duplicate decoded key"
            );
        }


        // Длинный ключ с escape-последовательностью.
        //
        // Проверяем корректную сборку декодированного ключа,
        // полученного SAX-обработчиком несколькими частями.
        const std::string prefix(1500, 'k');

        const auto repeated =
            "{\"" + prefix + "\\u0061\":1,\"" +
            prefix + "a\":2}";

        check_error(
            qxs::parse_json(repeated),
            JsonErrc::duplicate_key,
            "long escaped key"
        );


        // --------------------------------------------------------
        // Некорректный синтаксис.
        // --------------------------------------------------------

        for (const auto* text :
        {
            "",
            " ",
            "{",
            "[1,]",
            "{\"x\":1,}",
            "/*x*/{}",
            "{} {}",
            "NaN",
            "Infinity",
            "-Infinity",
            "01",
            "1.",
            "+1",
            R"("\uD800")",
            R"("\uDC00")",
            "\xEF\xBB\xBF{}"
        })
        {
            check(
                !qxs::parse_json(text),
                "malformed or nonstandard JSON"
            );
        }


        // --------------------------------------------------------
        // Некорректные UTF-8 и управляющие символы.
        // --------------------------------------------------------

        const std::string bad_utf8{
            "\"\xC0\xAF\""
        };

        check(
            !qxs::parse_json(bad_utf8),
            "invalid UTF-8 rejected"
        );

        // Создаём строку с настоящим нулевым байтом внутри.
        //
        // Передаём длину явно, иначе конструктор остановится
        // на первом символе '\0'.
        const std::string raw_nul{
            "\"a\0b\"",
            5
        };

        check(
            !qxs::parse_json(raw_nul),
            "unescaped NUL rejected"
        );


        // --------------------------------------------------------
        // Числовые значения.
        // --------------------------------------------------------

        check(
            !qxs::parse_json("1e400"),
            "floating-point overflow rejected"
        );

        check(
            qxs::parse_json("1.25").has_value(),
            "finite decimal accepted"
        );


        // Проверяем точное максимальное значение uint64_t.
        const auto maximum = qxs::parse_json(
            "18446744073709551615"
        );

        check(
            maximum &&
            maximum->is_uint64() &&
            maximum->as_uint64() ==
                std::numeric_limits<std::uint64_t>::max(),
            "exact uint64 max"
        );


        // Проверяем точное минимальное значение int64_t.
        const auto minimum = qxs::parse_json(
            "-9223372036854775808"
        );

        check(
            minimum &&
            minimum->is_int64() &&
            minimum->as_int64() ==
                std::numeric_limits<std::int64_t>::min(),
            "exact int64 min"
        );
    }


    // ============================================================
    // Проверка ресурсных ограничений.
    // ============================================================

    void test_limits()
    {
        qxs::JsonLimits limits;

        // --------------------------------------------------------
        // Максимальный размер исходного документа.
        // --------------------------------------------------------

        limits.max_bytes = 2;

        check(
            qxs::parse_json("{}", limits).has_value(),
            "exact byte limit"
        );

        check_error(
            qxs::parse_json(" {}", limits),
            JsonErrc::limit_exceeded,
            "byte limit"
        );


        // --------------------------------------------------------
        // Максимальная глубина вложенности.
        // --------------------------------------------------------

        // Восстанавливаем значения по умолчанию.
        limits = {};

        limits.max_depth = 2;

        check(
            qxs::parse_json(
                "{\"a\":[]}",
                limits
            ).has_value(),
            "exact depth limit"
        );

        check_error(
            qxs::parse_json(
                "{\"a\":[{}]}",
                limits
            ),
            JsonErrc::limit_exceeded,
            "depth limit"
        );

        limits.max_depth = 129;

        check_error(
            qxs::parse_json("{}", limits),
            std::errc::invalid_argument,
            "invalid depth option"
        );

        limits.max_depth = 0;

        check_error(
            qxs::parse_json("{}", limits),
            std::errc::invalid_argument,
            "zero depth option"
        );


        // --------------------------------------------------------
        // Максимальное количество JSON-значений.
        // --------------------------------------------------------

        limits = {};

        limits.max_nodes = 4;

        // Здесь четыре значения:
        //
        // 1. корневой массив;
        // 2. пустой объект;
        // 3. число;
        // 4. null.
        check(
            qxs::parse_json(
                "[{},1,null]",
                limits
            ).has_value(),
            "exact node count"
        );

        check_error(
            qxs::parse_json(
                "[{},1,null,false]",
                limits
            ),
            JsonErrc::limit_exceeded,
            "node limit"
        );

        limits.max_nodes = 0;

        check_error(
            qxs::parse_json("null", limits),
            JsonErrc::limit_exceeded,
            "zero node limit"
        );


        // --------------------------------------------------------
        // Размер декодированных ключей и строк.
        // --------------------------------------------------------

        limits = {};

        limits.max_key_bytes = 1;

        limits.max_string_bytes = 2;

        // \u0061 — один байт UTF-8.
        // \u00E9 — два байта UTF-8.
        check(
            qxs::parse_json(
                R"({"\u0061":"\u00E9"})",
                limits
            ).has_value(),
            "decoded byte limits"
        );

        check_error(
            qxs::parse_json(
                R"({"ab":0})",
                limits
            ),
            JsonErrc::limit_exceeded,
            "key limit"
        );

        check_error(
            qxs::parse_json(
                R"({"a":"abc"})",
                limits
            ),
            JsonErrc::limit_exceeded,
            "string limit"
        );

        check_error(
            qxs::parse_json(
                R"({"a":"😀"})",
                limits
            ),
            JsonErrc::limit_exceeded,
            "UTF-8 byte limit"
        );

        // Нулевой лимит позволяет только пустые строки и ключи.
        limits.max_key_bytes = 0;
        limits.max_string_bytes = 0;

        check(
            qxs::parse_json(
                R"({"":""})",
                limits
            ).has_value(),
            "zero-length key and string"
        );
    }


    // ============================================================
    // Проверка конфигураций.
    // ============================================================

    void test_config()
    {
        // constexpr позволяет определить неизменяемую схему
        // непосредственно при компиляции.
        //
        // std::array автоматически определяет размер
        // и тип элементов.
        constexpr std::array rules{
            qxs::FieldRule{
                "enabled",
                qxs::FieldType::boolean
            },

            qxs::FieldRule{
                "port",
                qxs::FieldType::integer
            },

            qxs::FieldRule{
                "name",
                qxs::FieldType::string,
                false
            }
        };

        const auto config = qxs::parse_config(
            R"({"enabled":true,"port":8080})"
        );

        check(
            config.has_value(),
            "config object"
        );

        check(
            qxs::validate_fields(
                *config,
                rules
            ).has_value(),
            "optional field absent"
        );

        const auto port = qxs::integer_as_uint64(
            config->at("port"),
            1,
            65535
        );

        check(
            port && *port == 8080,
            "port in range"
        );


        // --------------------------------------------------------
        // Конфигурация должна быть JSON-объектом.
        // --------------------------------------------------------

        check_error(
            qxs::parse_config("[]"),
            JsonErrc::expected_object,
            "config root type"
        );

        check_error(
            qxs::parse_config(
                R"({"port":80,"port":81})"
            ),
            JsonErrc::duplicate_key,
            "duplicate config key"
        );


        // --------------------------------------------------------
        // Проверка ошибок отдельных полей.
        // --------------------------------------------------------

        // Лямбда-функция позволяет создать локальный
        // вспомогательный алгоритм прямо внутри test_config.
        //
        // [&] захватывает используемые внешние переменные
        // по ссылке, в данном случае rules.
        const auto check_fields = [&](
            std::string_view text,
            JsonErrc code,
            std::string_view field
        )
        {
            const auto parsed =
                qxs::parse_config(text);

            check(
                parsed.has_value(),
                "field fixture valid JSON"
            );

            const auto result =
                qxs::validate_fields(*parsed, rules);

            check(
                !result &&
                result.error().code == code &&
                result.error().field == field,
                "field validation diagnostic"
            );
        };

        check_fields(
            R"({"enabled":true})",
            JsonErrc::missing_field,
            "port"
        );

        check_fields(
            R"({"enabled":true,"port":80,"extra":0})",
            JsonErrc::unknown_field,
            "extra"
        );

        check_fields(
            R"({"enabled":"true","port":80})",
            JsonErrc::wrong_type,
            "enabled"
        );

        check_fields(
            R"({"enabled":true,"port":80.0})",
            JsonErrc::wrong_type,
            "port"
        );

        check_fields(
            R"({"enabled":true,"port":80,"name":null})",
            JsonErrc::wrong_type,
            "name"
        );


        // --------------------------------------------------------
        // Проверка неправильной схемы.
        // --------------------------------------------------------

        constexpr std::array duplicate_rules{
            qxs::FieldRule{
                "port",
                qxs::FieldType::integer
            },

            qxs::FieldRule{
                "port",
                qxs::FieldType::number
            }
        };

        const auto bad_schema =
            qxs::validate_fields(
                *config,
                duplicate_rules
            );

        check(
            !bad_schema &&
            bad_schema.error().code ==
                std::errc::invalid_argument,
            "duplicate rule"
        );


        constexpr std::array invalid_rules{
            qxs::FieldRule{
                "port",
                static_cast<qxs::FieldType>(99)
            }
        };

        const auto invalid_schema =
            qxs::validate_fields(
                *config,
                invalid_rules
            );

        check(
            !invalid_schema &&
            invalid_schema.error().code ==
                std::errc::invalid_argument,
            "invalid field type"
        );


        // --------------------------------------------------------
        // Проверки безопасного преобразования чисел.
        // --------------------------------------------------------

        // Для создания скалярных boost::json::value здесь
        // намеренно используем круглые скобки.
        //
        // Фигурные скобки могут выбрать конструктор,
        // принимающий initializer_list для JSON-контейнера.
        check_error(
            qxs::integer_as_uint64(
                bj::value(-1)
            ),
            JsonErrc::out_of_range,
            "negative unsigned"
        );

        check_error(
            qxs::integer_as_uint64(
                bj::value(65536),
                1,
                65535
            ),
            JsonErrc::out_of_range,
            "port overflow"
        );

        check_error(
            qxs::integer_as_int64(
                bj::value(
                    std::numeric_limits<std::uint64_t>::max()
                )
            ),
            JsonErrc::out_of_range,
            "unsigned to signed overflow"
        );

        check_error(
            qxs::integer_as_int64(
                bj::value(1.0)
            ),
            JsonErrc::wrong_type,
            "double to integer forbidden"
        );

        check_error(
            qxs::integer_as_int64(
                bj::value("1")
            ),
            JsonErrc::wrong_type,
            "string to integer forbidden"
        );

        check_error(
            qxs::integer_as_int64(
                bj::value(true)
            ),
            JsonErrc::wrong_type,
            "bool to integer forbidden"
        );

        check_error(
            qxs::integer_as_int64(
                bj::value(1),
                2,
                1
            ),
            std::errc::invalid_argument,
            "invalid range"
        );


        // Проверяем включительность границ.
        const auto endpoint =
            qxs::integer_as_int64(
                bj::value(-7),
                -7,
                -7
            );

        check(
            endpoint && *endpoint == -7,
            "inclusive range"
        );


        const auto unsigned_endpoint =
            qxs::integer_as_uint64(
                bj::value(
                    std::numeric_limits<std::uint64_t>::max()
                )
            );

        check(
            unsigned_endpoint &&
            *unsigned_endpoint ==
                std::numeric_limits<std::uint64_t>::max(),
            "exact unsigned endpoint"
        );
    }


    // ============================================================
    // Проверка остальных типов и вложенных конфигураций.
    // ============================================================

    void test_other_types()
    {
        constexpr std::array rules{
            qxs::FieldRule{
                "null",
                qxs::FieldType::null_value
            },

            qxs::FieldRule{
                "value",
                qxs::FieldType::number
            },

            qxs::FieldRule{
                "array",
                qxs::FieldType::array
            },

            qxs::FieldRule{
                "object",
                qxs::FieldType::object
            },

            qxs::FieldRule{
                "any",
                qxs::FieldType::any
            }
        };

        auto config = qxs::parse_config(
            R"({"null":null,"value":1.25,"array":[],"object":{"x":1},"any":false})"
        );

        check(
            config &&
            qxs::validate_fields(*config, rules),
            "all remaining field types"
        );


        // --------------------------------------------------------
        // Проверка вложенного объекта отдельной схемой.
        // --------------------------------------------------------

        constexpr std::array nested_rules{
            qxs::FieldRule{
                "x",
                qxs::FieldType::integer
            }
        };

        check(
            qxs::validate_fields(
                config->at("object").as_object(),
                nested_rules
            ).has_value(),
            "nested schema"
        );


        // --------------------------------------------------------
        // Программно созданное некорректное значение.
        // --------------------------------------------------------

        // DOM может быть создан или изменён приложением
        // без использования нашего строгого парсера.
        //
        // Проверяем, что поле number отклоняет бесконечность.
        config->at("value") =
            std::numeric_limits<double>::infinity();

        const auto invalid =
            qxs::validate_fields(*config, rules);

        check(
            !invalid &&
            invalid.error().code == JsonErrc::wrong_type,
            "nonfinite DOM number"
        );


        // --------------------------------------------------------
        // Число больше UINT64_MAX.
        // --------------------------------------------------------

        const auto oversized =
            qxs::parse_json("18446744073709551616");

        // Boost может представить такое число через double.
        //
        // Однако получение uint64_t не должно приводить
        // к скрытому округлению или переполнению.
        check(
            !oversized ||
            !qxs::integer_as_uint64(*oversized),
            "oversized integer never narrowed"
        );


        // Пустой объект соответствует пустой схеме.
        const auto empty =
            qxs::parse_config("{}");

        check(
            empty &&
            qxs::validate_fields(*empty, {}).has_value(),
            "empty schema"
        );
    }


    // ============================================================
    // Временное файловое окружение тестов.
    // ============================================================

    class Fixture
    {
    public:

        Fixture()
        {
            // mkdtemp заменяет XXXXXX уникальным именем
            // и атомарно создаёт временный каталог.
            char pattern[] =
                "/tmp/qxslib-json-XXXXXX";

            const char* created =
                ::mkdtemp(pattern);

            check(
                created != nullptr,
                "mkdtemp failed"
            );

            path = created;

            // Явно устанавливаем разрешения.
            //
            // Не допускаем зависимости тестов от системного umask.
            check(
                ::chmod(path.c_str(), 0700) == 0,
                "fixture permissions"
            );
        }


        ~Fixture()
        {
            // Удаляем исключительно созданный нами
            // временный каталог.
            //
            // Деструктор не должен выбрасывать исключения.
            std::error_code ignored;

            fs::remove_all(path, ignored);
        }


        Fixture(const Fixture&) = delete;

        Fixture& operator=(const Fixture&) = delete;


        fs::path path;
    };


    // Создаём тестовые файлы независимым механизмом,
    // чтобы проверка чтения не зависела от atomic_write_file().
    void write_fixture(
        const fs::path& path,
        std::string_view content
    )
    {
        std::ofstream out{
            path,
            std::ios::binary | std::ios::trunc
        };

        check(
            out.is_open(),
            "fixture open"
        );

        out.write(
            content.data(),
            static_cast<std::streamsize>(
                content.size()
            )
        );

        out.close();

        check(
            out.good(),
            "fixture write"
        );

        check(
            ::chmod(path.c_str(), 0600) == 0,
            "fixture file mode"
        );
    }


    // ============================================================
    // Проверка файловой загрузки.
    // ============================================================

    void test_loading()
    {
        Fixture fixture;

        const auto path =
            fixture.path / "config.json";

        write_fixture(
            path,
            R"({"enabled":true})"
        );

        const auto config =
            qxs::load_config(path);

        check(
            config &&
            config->at("enabled").as_bool(),
            "config file loading"
        );


        // --------------------------------------------------------
        // Отсутствующий файл.
        // --------------------------------------------------------

        check_error(
            qxs::load_config(
                fixture.path / "missing"
            ),
            std::errc::no_such_file_or_directory,
            "missing file"
        );


        // --------------------------------------------------------
        // Ограничение размера до начала парсинга.
        // --------------------------------------------------------

        qxs::JsonLimits limits;

        limits.max_bytes = 2;

        check_error(
            qxs::load_config(path, limits),
            qxs::Errc::size_limit_exceeded,
            "file size bounded before parse"
        );


        // --------------------------------------------------------
        // Недопустимые типы файлов.
        // --------------------------------------------------------

        fs::create_symlink(
            path,
            fixture.path / "alias"
        );

        check(
            !qxs::load_config(
                fixture.path / "alias"
            ),
            "symlink not followed"
        );

        check(
            !qxs::load_json(fixture.path),
            "directory rejected"
        );


        // Именованный канал FIFO не должен
        // приводить к бесконечному ожиданию.
        const auto fifo =
            fixture.path / "fifo";

        check(
            ::mkfifo(fifo.c_str(), 0600) == 0,
            "mkfifo"
        );

        check(
            !qxs::load_json(fifo),
            "FIFO rejected"
        );


        // --------------------------------------------------------
        // Дублирующиеся поля в файле.
        // --------------------------------------------------------

        write_fixture(
            path,
            R"({"a":1,"a":2})"
        );

        check_error(
            qxs::load_config(path),
            JsonErrc::duplicate_key,
            "file duplicate rejected"
        );


        // Ранее загруженное дерево остаётся корректным,
        // несмотря на последующее изменение файла.
        check(
            config->at("enabled").as_bool(),
            "loaded snapshot owns its contents"
        );


        // --------------------------------------------------------
        // Различие между JSON и Config.
        // --------------------------------------------------------

        write_fixture(path, "[1,2]");

        check(
            qxs::load_json(path).has_value(),
            "general JSON file accepts array"
        );

        check_error(
            qxs::load_config(path),
            JsonErrc::expected_object,
            "config file rejects array"
        );
    }

}


// ================================================================
// Точка входа тестового приложения.
// ================================================================

int main()
{
    try
    {
        test_json();

        test_limits();

        test_config();

        test_other_types();

        test_loading();

        std::cout
            << "QXSLib JSON and config tests passed\n";

        return EXIT_SUCCESS;
    }
    catch (const std::exception& error)
    {
        // Возвращаем ненулевой код завершения,
        // чтобы CTest зарегистрировал неудачный тест.
        std::cerr
            << error.what()
            << '\n';

        return EXIT_FAILURE;
    }
}
