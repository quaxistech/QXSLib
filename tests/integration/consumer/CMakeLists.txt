cmake_minimum_required(VERSION 3.28)

project(
    QXSLibConsumerTest
    LANGUAGES CXX
)

# ============================================================
# Проверяем подключение QXSLib в качестве зависимости.
#
# Внешнему приложению требуется только компонент Log.
#
# Core подключается автоматически через транзитивную
# зависимость QXS::log.
#
# Собственные тесты библиотеки, JSON, Config и Net
# не должны собираться.
# ============================================================

set(QXSLIB_BUILD_TESTS OFF)

set(QXSLIB_BUILD_JSON OFF)

set(QXSLIB_BUILD_LOG ON)

set(QXSLIB_BUILD_NET OFF)

# ============================================================
# Подключение исходного дерева QXSLib.
#
# CMAKE_CURRENT_LIST_DIR содержит абсолютный путь
# к каталогу текущего CMakeLists.txt.
#
# Второй параметр add_subdirectory определяет отдельный
# каталог сборочных артефактов подключаемой библиотеки.
# ============================================================

add_subdirectory(
    "${CMAKE_CURRENT_LIST_DIR}/../../.."
    "${CMAKE_CURRENT_BINARY_DIR}/qxslib"
)

# ============================================================
# Проверяем наличие обязательных компонентов.
#
# TARGET позволяет проверить существование CMake-цели.
#
# FATAL_ERROR немедленно прекращает конфигурацию проекта,
# если обязательная цель отсутствует.
# ============================================================

if(NOT TARGET QXS::core)
    message(FATAL_ERROR "Missing QXS::core")
endif()

if(NOT TARGET QXS::log)
    message(FATAL_ERROR "Missing QXS::log")
endif()

# ============================================================
# Проверяем отсутствие ненужных компонентов.
#
# Включение QXS::log не должно автоматически приводить
# к сборке JSON, Config или сетевого ядра.
# ============================================================

if(TARGET QXS::json OR TARGET QXS::config)
    message(FATAL_ERROR "Unexpected JSON dependency")
endif()

if(TARGET QXS::net)
    message(FATAL_ERROR "Unexpected network dependency")
endif()

# ============================================================
# Проверяем отсутствие внутренних тестовых приложений.
#
# Потребитель библиотеки не должен автоматически
# собирать её собственные тесты.
# ============================================================

if(
    TARGET qxs_core_test OR
    TARGET qxslib_foundation_test OR
    TARGET qxslib_json_config_test OR
    TARGET qxslib_log_test OR
    TARGET qxslib_net_test OR
    TARGET qxslib_net_tls_test
)

    message(FATAL_ERROR "Unexpected QXSLib tests")

endif()

# ============================================================
# Создаём самостоятельное приложение-потребитель.
# ============================================================

add_executable(
    qxslib_consumer_test
    main.cpp
)

# Подключаем только Log.
#
# Core, spdlog, необходимые заголовки и параметры линковки
# должны передаваться транзитивно.
#
# Требование стандарта C++23 также передаётся
# через публичные свойства QXS::log.
target_link_libraries(
    qxslib_consumer_test
    PRIVATE
        QXS::log
)

# ============================================================
# Свойства компиляции тестового приложения.
#
# CXX_EXTENSIONS OFF:
# используем стандартный C++ без GNU-расширений.
#
# CXX_SCAN_FOR_MODULES OFF:
# отключаем сканирование зависимостей C++ Modules,
# поскольку в данном проекте они не используются.
# ============================================================

set_target_properties(
    qxslib_consumer_test
    PROPERTIES
        CXX_EXTENSIONS OFF
        CXX_SCAN_FOR_MODULES OFF
)

# ============================================================
# Включаем автоматическое тестирование
# самостоятельного приложения-потребителя.
# ============================================================

enable_testing()

add_test(
    NAME qxslib.external_consumer
    COMMAND qxslib_consumer_test
)

# Ограничиваем продолжительность тестового процесса,
# чтобы возможное зависание не блокировало CTest.
set_tests_properties(
    qxslib.external_consumer
    PROPERTIES
        TIMEOUT 20
)
