cmake_minimum_required(VERSION 3.28)
project(QXSLibWebSocketConsumerTest LANGUAGES CXX)

# Не требуем HTTP/curl, JSON, Log или Python при использовании WebSocket.
# Проверяется исключительно публичный интерфейс статической библиотеки.
set(QXSLIB_BUILD_TESTS OFF)
set(QXSLIB_BUILD_JSON OFF)
set(QXSLIB_BUILD_LOG OFF)
set(QXSLIB_BUILD_NET ON)
set(QXSLIB_BUILD_HTTP OFF)
set(QXSLIB_BUILD_WEBSOCKET ON)
set(QXSLIB_BUILD_SERVER OFF)

add_subdirectory("${CMAKE_CURRENT_LIST_DIR}/../../.." "${CMAKE_CURRENT_BINARY_DIR}/qxslib")

if(NOT TARGET QXS::core OR NOT TARGET QXS::net OR NOT TARGET QXS::websocket)
    message(FATAL_ERROR "Missing WebSocket dependencies")
endif()
if(TARGET QXS::json OR TARGET QXS::config OR TARGET QXS::log OR TARGET QXS::http OR TARGET QXS::server)
    message(FATAL_ERROR "Unexpected optional components")
endif()
if(TARGET qxs_core_test OR TARGET qxslib_foundation_test OR
   TARGET qxslib_json_config_test OR TARGET qxslib_log_test OR
   TARGET qxslib_net_test OR TARGET qxslib_net_tls_test OR
   TARGET qxslib_http_test OR TARGET qxslib_websocket_test OR TARGET qxslib_server_test)
    message(FATAL_ERROR "Unexpected QXSLib tests")
endif()
add_executable(qxslib_websocket_consumer_test main.cpp)
target_link_libraries(qxslib_websocket_consumer_test PRIVATE QXS::websocket)
set_target_properties(qxslib_websocket_consumer_test PROPERTIES CXX_EXTENSIONS OFF CXX_SCAN_FOR_MODULES OFF)
enable_testing()
add_test(NAME qxslib.external_websocket_consumer COMMAND qxslib_websocket_consumer_test)
set_tests_properties(qxslib.external_websocket_consumer PROPERTIES TIMEOUT 20)
