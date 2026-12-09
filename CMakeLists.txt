# ============================================================
# QXSLib — универсальная библиотека C++23.
# ============================================================

cmake_minimum_required(VERSION 3.28)

project(
    QXSLib
    VERSION 0.1.0
    LANGUAGES CXX
)

# ============================================================
# Параметры сборки библиотеки.
# ============================================================

# При самостоятельной сборке QXSLib тесты включены.
#
# Если библиотека подключена к другому проекту,
# её собственные тесты по умолчанию не собираются.
option(
    QXSLIB_BUILD_TESTS
    "Build QXSLib tests"
    ${PROJECT_IS_TOP_LEVEL}
)

# ============================================================
# Дополнительные компоненты библиотеки.
# ============================================================

# При самостоятельной сборке QXSLib компоненты JSON и Config
# включаются по умолчанию.
#
# При подключении библиотеки к другому проекту потребитель
# должен явно указать, нужны ли ему эти компоненты.
#
# Таким образом, приложение, использующее только QXS::core,
# не обязано устанавливать Boost.JSON.
option(
    QXSLIB_BUILD_JSON
    "Build QXSLib JSON and config components"
    ${PROJECT_IS_TOP_LEVEL}
)

# ============================================================
# Журналирование.
#
# При самостоятельной сборке QXSLib модуль включён.
#
# При подключении библиотеки к приложению потребитель
# самостоятельно выбирает необходимость QXS::log.
#
# Отключённый модуль не требует spdlog и не создаёт
# фоновых потоков.
# ============================================================

option(
    QXSLIB_BUILD_LOG
    "Build QXSLib logging component"
    ${PROJECT_IS_TOP_LEVEL}
)

# ============================================================
# Сетевое ядро.
#
# При самостоятельной сборке QXSLib включается по умолчанию.
#
# При подключении библиотеки к приложению потребитель
# самостоятельно выбирает необходимость QXS::net.
#
# Отключённый модуль не требует Boost.URL и OpenSSL.
# ============================================================

option(
    QXSLIB_BUILD_NET
    "Build QXSLib network foundation"
    ${PROJECT_IS_TOP_LEVEL}
)

# ============================================================
# Основное ядро библиотеки.
# ============================================================

# Основные компоненты объединены в одну статическую библиотеку.
# Они не требуют дополнительных сторонних зависимостей.
add_library(
    qxs_core
    STATIC
        src/core/version.cpp
        src/core/error.cpp
        src/time/time.cpp
        src/filesystem/filesystem.cpp
        src/secrets/secrets.cpp
)

# Создаём альтернативное имя цели.
#
# Другие проекты будут подключать библиотеку
# под именем QXS::core.
add_library(
    QXS::core
    ALIAS
    qxs_core
)

# Требуем поддержку C++23.
#
# PUBLIC означает, что требование передаётся
# компонентам, использующим нашу библиотеку.
target_compile_features(
    qxs_core
    PUBLIC
        cxx_std_23
)

# Настраиваем свойства конкретной цели.
#
# Не изменяем глобальные настройки приложения,
# которое будет использовать QXSLib.
set_target_properties(
    qxs_core
    PROPERTIES
        CXX_EXTENSIONS OFF
        CXX_SCAN_FOR_MODULES OFF
        POSITION_INDEPENDENT_CODE ON
)

# Указываем расположение публичных заголовков.
#
# BUILD_INTERFACE применяется при использовании
# библиотеки непосредственно из исходного проекта.
target_include_directories(
    qxs_core
    PUBLIC
        "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>"
)

# Передаём версию из CMake в реализацию C++.
target_compile_definitions(
    qxs_core
    PRIVATE
        QXS_LIB_VERSION="${PROJECT_VERSION}"
)

# ============================================================
# Предупреждения компилятора.
# ============================================================

# Предупреждения относятся только к нашему коду
# и не навязываются использующим библиотеку проектам.
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")

    target_compile_options(
        qxs_core
        PRIVATE
            -Wall
            -Wextra
            -Wpedantic
            -Wconversion
            -Wshadow
    )

endif()

# ============================================================
# JSON и Config.
# ============================================================

if(QXSLIB_BUILD_JSON)

    # Если родительский проект уже подключил Boost.JSON,
    # используем существующую цель.
    #
    # Это позволяет избежать повторного поиска зависимости
    # и конфликтующих вариантов её подключения.
    if(NOT TARGET Boost::json)

        # CONFIG означает использование конфигурационного пакета,
        # предоставленного установленной библиотекой Boost.
        #
        # REQUIRED останавливает конфигурацию CMake,
        # если необходимый компонент не найден.
        #
        # 1.83 — минимальная версия, с которой проверена
        # используемая реализация в доступном окружении.
        # На основной машине используется Boost 1.90.
        find_package(
            Boost
            1.83
            CONFIG
            REQUIRED
            COMPONENTS json
        )

    endif()


    # ========================================================
    # JSON.
    # ========================================================

    add_library(
        qxs_json
        STATIC
            src/json/json.cpp
    )

    add_library(
        QXS::json
        ALIAS
        qxs_json
    )

    # PUBLIC используется намеренно.
    #
    # Публичные заголовки qxs_json содержат:
    #
    # - qxs::Result;
    # - boost::json::value;
    # - другие типы Boost.JSON.
    #
    # Следовательно, потребители должны автоматически
    # получать соответствующие заголовки и зависимости.
    target_link_libraries(
        qxs_json
        PUBLIC
            QXS::core
            Boost::json
    )


    # ========================================================
    # Config.
    # ========================================================

    add_library(
        qxs_config
        STATIC
            src/config/config.cpp
    )

    add_library(
        QXS::config
        ALIAS
        qxs_config
    )

    # Config зависит от JSON.
    #
    # QXS::core и Boost::json будут переданы транзитивно
    # через публичные зависимости QXS::json.
    target_link_libraries(
        qxs_config
        PUBLIC
            QXS::json
    )


    # ========================================================
    # Общие свойства новых целей.
    # ========================================================

    # foreach позволяет выполнить одинаковый набор настроек
    # для нескольких CMake targets без дублирования кода.
    foreach(target IN ITEMS qxs_json qxs_config)

        target_compile_features(
            ${target}
            PUBLIC
                cxx_std_23
        )

        set_target_properties(
            ${target}
            PROPERTIES
                CXX_EXTENSIONS OFF
                CXX_SCAN_FOR_MODULES OFF
                POSITION_INDEPENDENT_CODE ON
        )

        # Предупреждения относятся только к собственным
        # исходным файлам соответствующей библиотеки.
        if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")

            target_compile_options(
                ${target}
                PRIVATE
                    -Wall
                    -Wextra
                    -Wpedantic
                    -Wconversion
                    -Wshadow
            )

        endif()

    endforeach()

endif()

# ============================================================
# Автоматическое тестирование.
# ============================================================

if(QXSLIB_BUILD_TESTS)

    enable_testing()

    # Создаём тестовое приложение.
    add_executable(
        qxs_core_test
        tests/unit/core_test.cpp
    )

    # Подключаем библиотеку так же,
    # как её будут подключать другие проекты.
    target_link_libraries(
        qxs_core_test
        PRIVATE
            QXS::core
    )

    set_target_properties(
        qxs_core_test
        PROPERTIES
            CXX_EXTENSIONS OFF
            CXX_SCAN_FOR_MODULES OFF
    )

    # Регистрируем тест в CTest.
    add_test(
        NAME qxslib.core
        COMMAND qxs_core_test
    )
    # Тестируем универсальные компоненты фундаментального ядра.
    add_executable(
        qxslib_foundation_test
        tests/unit/foundation_test.cpp
    )

    # Тест использует тот же публичный интерфейс,
    # что и внешнее приложение.
    target_link_libraries(
        qxslib_foundation_test
        PRIVATE
            QXS::core
    )

    set_target_properties(
        qxslib_foundation_test
        PROPERTIES
            CXX_EXTENSIONS OFF
            CXX_SCAN_FOR_MODULES OFF
    )

    # Предупреждения проверяем и в коде новых тестов.
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")

        target_compile_options(
            qxslib_foundation_test
            PRIVATE
                -Wall
                -Wextra
                -Wpedantic
                -Wconversion
                -Wshadow
        )

    endif()

    # Регистрируем отдельный тест фундаментального ядра.
    add_test(
        NAME qxslib.foundation
        COMMAND qxslib_foundation_test
    )

    # Защищаем автоматическое тестирование от бесконечного ожидания,
    # например при регрессии работы с FIFO.
    set_tests_properties(
        qxslib.foundation
        PROPERTIES
            TIMEOUT 20
    )
endif()

# ============================================================
# Тестирование JSON и Config.
# ============================================================

# Тест создаётся только при выполнении двух условий:
#
# 1. Сборка тестов QXSLib включена.
# 2. Компоненты JSON и Config включены.
if(QXSLIB_BUILD_TESTS AND QXSLIB_BUILD_JSON)

    add_executable(
        qxslib_json_config_test
        tests/unit/json_config_test.cpp
    )

    # Достаточно подключить QXS::config.
    #
    # Остальные библиотеки будут подключены автоматически
    # через транзитивные зависимости.
    target_link_libraries(
        qxslib_json_config_test
        PRIVATE
            QXS::config
    )

    set_target_properties(
        qxslib_json_config_test
        PROPERTIES
            CXX_EXTENSIONS OFF
            CXX_SCAN_FOR_MODULES OFF
    )

    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")

        target_compile_options(
            qxslib_json_config_test
            PRIVATE
                -Wall
                -Wextra
                -Wpedantic
                -Wconversion
                -Wshadow
        )

    endif()

    # enable_testing() уже вызывается
    # в существующем блоке QXSLIB_BUILD_TESTS.
    add_test(
        NAME qxslib.json_config
        COMMAND qxslib_json_config_test
    )

    set_tests_properties(
        qxslib.json_config
        PROPERTIES
            TIMEOUT 20
    )

endif()

# ============================================================
# Log.
# ============================================================

if(QXSLIB_BUILD_LOG)

    # Используем существующую CMake-цель, если spdlog
    # уже предоставлен родительским проектом.
    #
    # Совместимость заголовков дополнительно проверяется
    # непосредственно в src/log/log.cpp.
    if(NOT TARGET spdlog::spdlog)

        find_package(
            spdlog
            1.15.3
            CONFIG
            REQUIRED
        )

    endif()

    # FindThreads предоставляет переносимую CMake-цель
    # для системной поддержки потоков.
    find_package(Threads REQUIRED)

    # ========================================================
    # Статическая библиотека журналирования.
    # ========================================================

    add_library(
        qxs_log
        STATIC
            src/log/log.cpp
            src/log/event_format.cpp
    )

    add_library(
        QXS::log
        ALIAS
        qxs_log
    )

    # PUBLIC:
    #
    # Публичный заголовок log.hpp использует qxs::Result
    # и spdlog::sink_ptr.
    #
    # Следовательно, заголовки и соответствующие зависимости
    # должны автоматически получать потребители QXS::log.
    #
    # PRIVATE:
    #
    # Threads относится к реализации нашего компонента.
    # CMake сохраняет необходимую линковочную зависимость
    # статической библиотеки.
    target_link_libraries(
        qxs_log
        PUBLIC
            QXS::core
            spdlog::spdlog
        PRIVATE
            Threads::Threads
    )

    target_compile_features(
        qxs_log
        PUBLIC
            cxx_std_23
    )

    set_target_properties(
        qxs_log
        PROPERTIES
            CXX_EXTENSIONS OFF
            CXX_SCAN_FOR_MODULES OFF
            POSITION_INDEPENDENT_CODE ON
    )

    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")

        target_compile_options(
            qxs_log
            PRIVATE
                -Wall
                -Wextra
                -Wpedantic
                -Wconversion
                -Wshadow
        )

    endif()

    # ========================================================
    # Автоматическое тестирование Log.
    # ========================================================

    if(QXSLIB_BUILD_TESTS)

        add_executable(
            qxslib_log_test
            tests/unit/log_test.cpp
        )

        target_link_libraries(
            qxslib_log_test
            PRIVATE
                QXS::log
        )

        set_target_properties(
            qxslib_log_test
            PROPERTIES
                CXX_EXTENSIONS OFF
                CXX_SCAN_FOR_MODULES OFF
        )

        if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")

            target_compile_options(
                qxslib_log_test
                PRIVATE
                    -Wall
                    -Wextra
                    -Wpedantic
                    -Wconversion
                    -Wshadow
            )

        endif()

        add_test(
            NAME qxslib.log
            COMMAND qxslib_log_test
        )

        # Защита от зависания конкурентных тестов.
        #
        # TIMEOUT применяется только к тестовому процессу.
        # Это не обещание аналогичного дедлайна shutdown
        # в приложении.
        set_tests_properties(
            qxslib.log
            PROPERTIES
                TIMEOUT 60
        )

    endif()

endif()

# ============================================================
# Net.
# ============================================================

if(QXSLIB_BUILD_NET)

    # ========================================================
    # Зависимости сетевого ядра.
    #
    # Используем существующую цель Boost::url,
    # если её уже предоставил родительский проект.
    #
    # Boost.URL является отдельной компилируемой библиотекой.
    #
    # Boost.Asio предоставляет необходимые сетевые интерфейсы
    # через заголовки Boost.
    # ========================================================

    if(NOT TARGET Boost::url)

        find_package(
            Boost
            1.83
            CONFIG
            REQUIRED
            COMPONENTS url
        )

    endif()

    # ========================================================
    # OpenSSL.
    #
    # Минимальное семейство версий — OpenSSL 3.
    #
    # На основной машине установлена версия 3.5.5.
    # ========================================================

    if(
        NOT TARGET OpenSSL::SSL OR
        NOT TARGET OpenSSL::Crypto
    )

        find_package(
            OpenSSL
            3.0
            REQUIRED
            COMPONENTS SSL Crypto
        )

    endif()

    if(NOT TARGET Threads::Threads)

        find_package(Threads REQUIRED)

    endif()

    # ========================================================
    # Статическая библиотека сетевого ядра.
    # ========================================================

    add_library(
        qxs_net
        STATIC
            src/net/error.cpp
            src/net/url.cpp
            src/net/endpoint.cpp
            src/net/control.cpp
            src/net/resolver.cpp
            src/net/tls.cpp
    )

    add_library(
        QXS::net
        ALIAS
        qxs_net
    )

    # ========================================================
    # PUBLIC dependencies.
    #
    # Публичные заголовки используют:
    #
    # - qxs::Result;
    # - Boost.Asio address;
    # - Boost.Asio tcp::endpoint;
    # - Boost.Asio any_io_executor;
    # - Boost.Asio SSL context;
    # - OpenSSL SSL.
    #
    # Поэтому потребителю необходимо автоматически передавать
    # соответствующие заголовки и параметры линковки.
    #
    # Boost::url также предоставляет транзитивную зависимость
    # от необходимых заголовков Boost.
    #
    # JSON, Config, Log, PostgreSQL, SQLite и libcurl
    # сетевому ядру не требуются.
    # ========================================================

    target_link_libraries(
        qxs_net
        PUBLIC
            QXS::core
            Boost::url
            OpenSSL::SSL
            OpenSSL::Crypto
            Threads::Threads
    )

    target_compile_features(
        qxs_net
        PUBLIC
            cxx_std_23
    )

    set_target_properties(
        qxs_net
        PROPERTIES
            CXX_EXTENSIONS OFF
            CXX_SCAN_FOR_MODULES OFF
            POSITION_INDEPENDENT_CODE ON
    )

    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")

        target_compile_options(
            qxs_net
            PRIVATE
                -Wall
                -Wextra
                -Wpedantic
                -Wconversion
                -Wshadow
        )

    endif()

    # ========================================================
    # Автоматическое тестирование сетевого ядра.
    # ========================================================

    if(QXSLIB_BUILD_TESTS)

        add_executable(
            qxslib_net_test
            tests/unit/net_test.cpp
        )

        add_executable(
            qxslib_net_tls_test
            tests/unit/net_tls_test.cpp
        )

        # Одинаковые настройки обоих тестовых приложений.
        #
        # foreach позволяет не дублировать один и тот же
        # набор target properties.
        foreach(
            target IN ITEMS
                qxslib_net_test
                qxslib_net_tls_test
        )

            target_link_libraries(
                ${target}
                PRIVATE
                    QXS::net
            )

            set_target_properties(
                ${target}
                PROPERTIES
                    CXX_EXTENSIONS OFF
                    CXX_SCAN_FOR_MODULES OFF
            )

            if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")

                target_compile_options(
                    ${target}
                    PRIVATE
                        -Wall
                        -Wextra
                        -Wpedantic
                        -Wconversion
                        -Wshadow
                )

            endif()

        endforeach()

        add_test(
            NAME qxslib.net
            COMMAND qxslib_net_test
        )

        add_test(
            NAME qxslib.net_tls
            COMMAND qxslib_net_tls_test
        )

        # Ограничиваем время выполнения тестовых процессов.
        #
        # Это защита тестирования от регрессий,
        # а не обещание аналогичного дедлайна
        # для системного DNS resolver.
        set_tests_properties(
            qxslib.net
            qxslib.net_tls
            PROPERTIES
                TIMEOUT 60
        )

    endif()

endif()
