cmake_minimum_required(VERSION 3.28)

project(
    QXSLibConsumerTest
    LANGUAGES CXX
)

# ============================================================
# Проверяем подключение QXSLib в качестве зависимости.
#
# Не включаем собственные тесты библиотеки.
# JSON и Config также не нужны.
# ============================================================

set(QXSLIB_BUILD_TESTS OFF)

set(QXSLIB_BUILD_JSON OFF)

set(QXSLIB_BUILD_LOG ON)

# Второй параметр add_subdirectory определяет отдельный
# каталог сборочных артефактов подключаемой библиотеки.
add_subdirectory(
    "${CMAKE_CURRENT_LIST_DIR}/../../.."
    "${CMAKE_CURRENT_BINARY_DIR}/qxslib"
)

if(NOT TARGET QXS::core)
    message(FATAL_ERROR "Missing QXS::core")
endif()

if(NOT TARGET QXS::log)
    message(FATAL_ERROR "Missing QXS::log")
endif()

if(TARGET QXS::json OR TARGET QXS::config)
    message(FATAL_ERROR "Unexpected JSON dependency")
endif()

if(TARGET qxs_core_test OR
   TARGET qxslib_foundation_test OR
   TARGET qxslib_json_config_test OR
   TARGET qxslib_log_test)

    message(FATAL_ERROR "Unexpected QXSLib tests")

endif()

add_executable(
    qxslib_consumer_test
    main.cpp
)

# Подключаем только Log.
#
# Core, spdlog, необходимые заголовки и параметры линковки
# должны передаваться транзитивно.
target_link_libraries(
    qxslib_consumer_test
    PRIVATE
        QXS::log
)

set_target_properties(
    qxslib_consumer_test
    PROPERTIES
        CXX_EXTENSIONS OFF
        CXX_SCAN_FOR_MODULES OFF
)

enable_testing()

add_test(
    NAME qxslib.external_consumer
    COMMAND qxslib_consumer_test
)

set_tests_properties(
    qxslib.external_consumer
    PROPERTIES
        TIMEOUT 20
)
