cmake_minimum_required(VERSION 3.28)

project(QXSLibConsumerTest LANGUAGES CXX)

# Внешнему приложению нужен только Log. Его зависимость Core
# подключается автоматически; новые компоненты не должны включаться.
set(QXSLIB_BUILD_TESTS OFF)
set(QXSLIB_BUILD_JSON OFF)
set(QXSLIB_BUILD_LOG ON)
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
set(QXSLIB_BUILD_ENCODING OFF)
set(QXSLIB_BUILD_CONCURRENCY OFF)
set(QXSLIB_BUILD_PROCESS OFF)
set(QXSLIB_BUILD_METRICS OFF)
set(QXSLIB_BUILD_HEALTH OFF)
set(QXSLIB_BUILD_CLI OFF)
set(QXSLIB_BUILD_RUNTIME OFF)

# Второй аргумент add_subdirectory задаёт отдельный build-каталог.
add_subdirectory(
    "${CMAKE_CURRENT_LIST_DIR}/../../.."
    "${CMAKE_CURRENT_BINARY_DIR}/qxslib"
)

if(NOT TARGET QXS::core OR NOT TARGET QXS::log)
    message(FATAL_ERROR "Missing Core or Log")
endif()

if(TARGET QXS::json OR TARGET QXS::config OR TARGET QXS::net OR TARGET QXS::http OR TARGET QXS::websocket OR TARGET QXS::server OR
   TARGET QXS::db OR TARGET QXS::postgres OR TARGET QXS::sqlite OR TARGET QXS::journal OR
   TARGET QXS::decimal OR TARGET QXS::money OR TARGET QXS::math OR TARGET QXS::crypto OR TARGET QXS::encoding OR
   TARGET QXS::concurrency OR TARGET QXS::process OR TARGET QXS::metrics OR TARGET QXS::health OR TARGET QXS::cli OR TARGET QXS::runtime)
    message(FATAL_ERROR "Unexpected optional components")
endif()

# Внешний потребитель не должен собирать ни один unit test QXSLib.
if(TARGET qxs_core_test OR TARGET qxslib_foundation_test OR
   TARGET qxslib_json_config_test OR TARGET qxslib_log_test OR
   TARGET qxslib_net_test OR TARGET qxslib_net_tls_test OR TARGET qxslib_http_test OR TARGET qxslib_websocket_test OR TARGET qxslib_server_test OR
   TARGET qxslib_postgres_test OR TARGET qxslib_sqlite_test OR TARGET qxslib_journal_test OR
   TARGET qxslib_decimal_test OR TARGET qxslib_money_test OR TARGET qxslib_math_test OR TARGET qxslib_crypto_test OR TARGET qxslib_encoding_test OR
   TARGET qxslib_concurrency_test OR TARGET qxslib_process_test OR TARGET qxslib_metrics_test OR TARGET qxslib_health_test OR TARGET qxslib_cli_test OR TARGET qxslib_runtime_test)
    message(FATAL_ERROR "Unexpected QXSLib tests")
endif()

add_executable(qxslib_consumer_test main.cpp)
# Не подключаем вручную spdlog, Core или include/.
target_link_libraries(qxslib_consumer_test PRIVATE QXS::log)
set_target_properties(qxslib_consumer_test PROPERTIES CXX_EXTENSIONS OFF CXX_SCAN_FOR_MODULES OFF)

enable_testing()
add_test(NAME qxslib.external_consumer COMMAND qxslib_consumer_test)
set_tests_properties(qxslib.external_consumer PROPERTIES TIMEOUT 20)
