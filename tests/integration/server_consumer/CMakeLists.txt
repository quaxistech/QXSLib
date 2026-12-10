cmake_minimum_required(VERSION 3.28)
project(QXSLibServerConsumerTest LANGUAGES CXX)

# Выбираем только Server и его публичную зависимость Net. Ни libcurl,
# ни клиентский WebSocket, ни тестовые Python/openssl CLI не нужны.
set(QXSLIB_BUILD_TESTS OFF)
set(QXSLIB_BUILD_JSON OFF)
set(QXSLIB_BUILD_LOG OFF)
set(QXSLIB_BUILD_NET ON)
set(QXSLIB_BUILD_HTTP OFF)
set(QXSLIB_BUILD_WEBSOCKET OFF)
set(QXSLIB_BUILD_SERVER ON)
set(QXSLIB_BUILD_POSTGRES OFF)
set(QXSLIB_BUILD_SQLITE OFF)
set(QXSLIB_BUILD_JOURNAL OFF)
add_subdirectory("${CMAKE_CURRENT_LIST_DIR}/../../.." "${CMAKE_CURRENT_BINARY_DIR}/qxslib")

if(NOT TARGET QXS::core OR NOT TARGET QXS::net OR NOT TARGET QXS::server)
    message(FATAL_ERROR "Missing Server dependencies")
endif()
if(TARGET QXS::json OR TARGET QXS::config OR TARGET QXS::log OR TARGET QXS::http OR TARGET QXS::websocket OR
   TARGET QXS::db OR TARGET QXS::postgres OR TARGET QXS::sqlite OR TARGET QXS::journal)
    message(FATAL_ERROR "Unexpected optional components")
endif()
if(TARGET qxs_core_test OR TARGET qxslib_foundation_test OR TARGET qxslib_json_config_test OR
   TARGET qxslib_log_test OR TARGET qxslib_net_test OR TARGET qxslib_net_tls_test OR
   TARGET qxslib_http_test OR TARGET qxslib_websocket_test OR TARGET qxslib_server_test OR
   TARGET qxslib_postgres_test OR TARGET qxslib_sqlite_test OR TARGET qxslib_journal_test)
    message(FATAL_ERROR "Unexpected QXSLib tests")
endif()
add_executable(qxslib_server_consumer_test main.cpp)
target_link_libraries(qxslib_server_consumer_test PRIVATE QXS::server)
set_target_properties(qxslib_server_consumer_test PROPERTIES CXX_EXTENSIONS OFF CXX_SCAN_FOR_MODULES OFF)
enable_testing()
add_test(NAME qxslib.external_server_consumer COMMAND qxslib_server_consumer_test)
set_tests_properties(qxslib.external_server_consumer PROPERTIES TIMEOUT 20)
