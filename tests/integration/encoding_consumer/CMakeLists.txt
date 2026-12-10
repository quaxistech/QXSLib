cmake_minimum_required(VERSION 3.28)
project(QXSLibEncodingConsumerTest LANGUAGES CXX)

# Проверяем только публичный target и его транзитивные зависимости.
# Никаких дополнительных include directories, link flags или test tools.
set(QXSLIB_BUILD_TESTS OFF)
set(QXSLIB_BUILD_JSON OFF)
set(QXSLIB_BUILD_LOG OFF)
set(QXSLIB_BUILD_NET OFF)
set(QXSLIB_BUILD_HTTP OFF)
set(QXSLIB_BUILD_WEBSOCKET OFF)
set(QXSLIB_BUILD_SERVER OFF)
set(QXSLIB_BUILD_POSTGRES OFF)
set(QXSLIB_BUILD_SQLITE OFF)
set(QXSLIB_BUILD_JOURNAL OFF)
set(QXSLIB_BUILD_DECIMAL OFF)
set(QXSLIB_BUILD_MONEY OFF)
set(QXSLIB_BUILD_MATH OFF)
set(QXSLIB_BUILD_CRYPTO OFF)
set(QXSLIB_BUILD_ENCODING ON)
add_subdirectory("${CMAKE_CURRENT_LIST_DIR}/../../.." "${CMAKE_CURRENT_BINARY_DIR}/qxslib")

if(NOT TARGET QXS::core OR NOT TARGET QXS::encoding)
    message(FATAL_ERROR "Missing component dependencies")
endif()
if(TARGET QXS::json OR TARGET QXS::config OR TARGET QXS::log OR TARGET QXS::net OR
   TARGET QXS::http OR TARGET QXS::websocket OR TARGET QXS::server OR TARGET QXS::db OR
   TARGET QXS::postgres OR TARGET QXS::sqlite OR TARGET QXS::journal OR TARGET QXS::decimal OR
   TARGET QXS::money OR TARGET QXS::math OR TARGET QXS::crypto)
    message(FATAL_ERROR "Unexpected optional components")
endif()
if(TARGET qxs_core_test OR TARGET qxslib_foundation_test OR TARGET qxslib_json_config_test OR TARGET qxslib_log_test OR
   TARGET qxslib_net_test OR TARGET qxslib_net_tls_test OR TARGET qxslib_http_test OR TARGET qxslib_websocket_test OR
   TARGET qxslib_server_test OR TARGET qxslib_postgres_test OR TARGET qxslib_sqlite_test OR TARGET qxslib_journal_test OR
   TARGET qxslib_decimal_test OR TARGET qxslib_money_test OR TARGET qxslib_math_test OR TARGET qxslib_crypto_test OR
   TARGET qxslib_encoding_test)
    message(FATAL_ERROR "Unexpected QXSLib tests")
endif()
add_executable(qxslib_encoding_consumer_test main.cpp)
target_link_libraries(qxslib_encoding_consumer_test PRIVATE QXS::encoding)
set_target_properties(qxslib_encoding_consumer_test PROPERTIES CXX_EXTENSIONS OFF CXX_SCAN_FOR_MODULES OFF)
enable_testing()
add_test(NAME qxslib.external_encoding_consumer COMMAND qxslib_encoding_consumer_test)
set_tests_properties(qxslib.external_encoding_consumer PROPERTIES TIMEOUT 20)
