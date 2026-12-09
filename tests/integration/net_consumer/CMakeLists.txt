cmake_minimum_required(VERSION 3.28)

project(
    QXSLibNetConsumerTest
    LANGUAGES CXX
)

# ============================================================
# Внешний потребитель сетевого ядра.
#
# Включаем только действительно необходимый компонент.
# ============================================================

set(QXSLIB_BUILD_TESTS OFF)

set(QXSLIB_BUILD_JSON OFF)

set(QXSLIB_BUILD_LOG OFF)

set(QXSLIB_BUILD_NET ON)

add_subdirectory(
    "${CMAKE_CURRENT_LIST_DIR}/../../.."
    "${CMAKE_CURRENT_BINARY_DIR}/qxslib"
)

if(NOT TARGET QXS::core)
    message(FATAL_ERROR "Missing QXS::core")
endif()

if(NOT TARGET QXS::net)
    message(FATAL_ERROR "Missing QXS::net")
endif()

# Не должны появляться посторонние компоненты.
if(
    TARGET QXS::json OR
    TARGET QXS::config OR
    TARGET QXS::log
)

    message(FATAL_ERROR "Unexpected optional components")

endif()

# Собственные тесты библиотеки также отключены.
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

add_executable(
    qxslib_net_consumer_test
    main.cpp
)

# Все необходимые транзитивные зависимости
# должны прийти через QXS::net.
target_link_libraries(
    qxslib_net_consumer_test
    PRIVATE
        QXS::net
)

set_target_properties(
    qxslib_net_consumer_test
    PROPERTIES
        CXX_EXTENSIONS OFF
        CXX_SCAN_FOR_MODULES OFF
)

enable_testing()

add_test(
    NAME qxslib.external_net_consumer
    COMMAND qxslib_net_consumer_test
)

set_tests_properties(
    qxslib.external_net_consumer
    PROPERTIES
        TIMEOUT 20
)
