cmake_minimum_required(VERSION 3.28)
project(QXSLib VERSION 0.2.0 LANGUAGES CXX)

# Самостоятельная сборка включает компоненты и тесты. При add_subdirectory
# родитель явно выбирает нужные компоненты; глобальные флаги не меняем.
option(QXSLIB_BUILD_TESTS "Build QXSLib tests" ${PROJECT_IS_TOP_LEVEL})
option(QXSLIB_BUILD_JSON "Build QXSLib JSON and config components" ${PROJECT_IS_TOP_LEVEL})
option(QXSLIB_BUILD_LOG "Build QXSLib logging component" ${PROJECT_IS_TOP_LEVEL})
option(QXSLIB_BUILD_NET "Build QXSLib network foundation" ${PROJECT_IS_TOP_LEVEL})
option(QXSLIB_BUILD_HTTP "Build QXSLib asynchronous HTTP client" ${PROJECT_IS_TOP_LEVEL})
option(QXSLIB_BUILD_WEBSOCKET "Build QXSLib asynchronous WebSocket client" ${PROJECT_IS_TOP_LEVEL})
option(QXSLIB_BUILD_SERVER "Build QXSLib asynchronous HTTP and WebSocket server" ${PROJECT_IS_TOP_LEVEL})
option(QXSLIB_BUILD_POSTGRES "Build QXSLib PostgreSQL storage" ${PROJECT_IS_TOP_LEVEL})
option(QXSLIB_BUILD_SQLITE "Build QXSLib SQLite storage" ${PROJECT_IS_TOP_LEVEL})
option(QXSLIB_BUILD_JOURNAL "Build QXSLib durable SQLite operation journal" ${PROJECT_IS_TOP_LEVEL})
option(QXSLIB_BUILD_DECIMAL "Build QXSLib exact decimal arithmetic" ${PROJECT_IS_TOP_LEVEL})
option(QXSLIB_BUILD_MONEY "Build QXSLib asset-safe financial types" ${PROJECT_IS_TOP_LEVEL})
option(QXSLIB_BUILD_MATH "Build QXSLib checked integer arithmetic and statistics" ${PROJECT_IS_TOP_LEVEL})
option(QXSLIB_BUILD_CRYPTO "Build QXSLib cryptographic primitives" ${PROJECT_IS_TOP_LEVEL})
option(QXSLIB_BUILD_ENCODING "Build QXSLib canonical byte encodings" ${PROJECT_IS_TOP_LEVEL})
option(QXSLIB_BUILD_CONCURRENCY "Build QXSLib Bounded worker pool and scheduler" ${PROJECT_IS_TOP_LEVEL})
option(QXSLIB_BUILD_PROCESS "Build QXSLib Linux process and signals" ${PROJECT_IS_TOP_LEVEL})
option(QXSLIB_BUILD_METRICS "Build QXSLib Metrics and Prometheus exposition" ${PROJECT_IS_TOP_LEVEL})
option(QXSLIB_BUILD_HEALTH "Build QXSLib Health and readiness registry" ${PROJECT_IS_TOP_LEVEL})
option(QXSLIB_BUILD_CLI "Build QXSLib CLI11 service command line" ${PROJECT_IS_TOP_LEVEL})
option(QXSLIB_BUILD_RUNTIME "Build QXSLib Service lifecycle runtime" ${PROJECT_IS_TOP_LEVEL})
# Пример приложения opt-in для потребителя; полная standalone test
# configuration собирает его автоматически. Изолированные targets не меняются.
option(QXSLIB_BUILD_EXAMPLES "Build QXSLib service example" OFF)

if(QXSLIB_BUILD_HTTP AND NOT QXSLIB_BUILD_NET)
    message(FATAL_ERROR "QXSLIB_BUILD_HTTP requires QXSLIB_BUILD_NET")
endif()
if(QXSLIB_BUILD_WEBSOCKET AND NOT QXSLIB_BUILD_NET)
    message(FATAL_ERROR "QXSLIB_BUILD_WEBSOCKET requires QXSLIB_BUILD_NET")
endif()
if(QXSLIB_BUILD_SERVER AND NOT QXSLIB_BUILD_NET)
    message(FATAL_ERROR "QXSLIB_BUILD_SERVER requires QXSLIB_BUILD_NET")
endif()

if(QXSLIB_BUILD_JOURNAL AND NOT QXSLIB_BUILD_SQLITE)
    message(FATAL_ERROR "QXSLIB_BUILD_JOURNAL requires QXSLIB_BUILD_SQLITE")
endif()
if(QXSLIB_BUILD_MONEY AND NOT QXSLIB_BUILD_DECIMAL)
    message(FATAL_ERROR "QXSLIB_BUILD_MONEY requires QXSLIB_BUILD_DECIMAL")
endif()

# Runtime координирует уже выбранные компоненты; не меняет опции родителя.
if(QXSLIB_BUILD_RUNTIME)
    foreach(dependency IN ITEMS CONCURRENCY METRICS HEALTH)
        if(NOT QXSLIB_BUILD_${dependency})
            message(FATAL_ERROR "QXSLIB_BUILD_RUNTIME requires QXSLIB_BUILD_${dependency}")
        endif()
    endforeach()
endif()

# Общие свойства сохраняют прежние настройки отдельных targets. PUBLIC
# передаёт потребителю минимальный стандарт; PRIVATE предупреждения — нет.
function(qxs_warnings target)
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow)
    endif()
endfunction()

function(qxs_library target)
    target_compile_features(${target} PUBLIC cxx_std_23)
    set_target_properties(${target} PROPERTIES
        CXX_EXTENSIONS OFF
        CXX_SCAN_FOR_MODULES OFF
        POSITION_INDEPENDENT_CODE ON
    )
    qxs_warnings(${target})
endfunction()

function(qxs_test target source dependency test_name timeout)
    add_executable(${target} ${source})
    target_link_libraries(${target} PRIVATE ${dependency})
    set_target_properties(${target} PROPERTIES CXX_EXTENSIONS OFF CXX_SCAN_FOR_MODULES OFF)
    qxs_warnings(${target})
    add_test(NAME ${test_name} COMMAND ${target})
    set_tests_properties(${test_name} PROPERTIES TIMEOUT ${timeout})
endfunction()

add_library(qxs_core STATIC
    src/core/version.cpp
    src/core/error.cpp
    src/time/time.cpp
    src/filesystem/filesystem.cpp
    src/secrets/secrets.cpp
)
add_library(QXS::core ALIAS qxs_core)
qxs_library(qxs_core)
# Все следующие библиотеки получают include/ через PUBLIC-зависимость core.
target_include_directories(qxs_core PUBLIC "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>")
target_compile_definitions(qxs_core PRIVATE QXS_LIB_VERSION="${PROJECT_VERSION}")

if(QXSLIB_BUILD_TESTS)
    enable_testing()
    # Сохраняем исходную конфигурацию первого теста (без изменения
    # его warning policy). Остальные тесты уже использовали предупреждения.
    add_executable(qxs_core_test tests/unit/core_test.cpp)
    target_link_libraries(qxs_core_test PRIVATE QXS::core)
    set_target_properties(qxs_core_test PROPERTIES CXX_EXTENSIONS OFF CXX_SCAN_FOR_MODULES OFF)
    add_test(NAME qxslib.core COMMAND qxs_core_test)
    qxs_test(qxslib_foundation_test tests/unit/foundation_test.cpp QXS::core qxslib.foundation 20)
endif()

if(QXSLIB_BUILD_JSON)
    # Не ищем повторно зависимость, уже предоставленную родительским проектом.
    if(NOT TARGET Boost::json)
        find_package(Boost 1.83 CONFIG REQUIRED COMPONENTS json)
    endif()
    add_library(qxs_json STATIC src/json/json.cpp)
    add_library(QXS::json ALIAS qxs_json)
    target_link_libraries(qxs_json PUBLIC QXS::core Boost::json)
    qxs_library(qxs_json)
    add_library(qxs_config STATIC src/config/config.cpp)
    add_library(QXS::config ALIAS qxs_config)
    target_link_libraries(qxs_config PUBLIC QXS::json)
    qxs_library(qxs_config)
    if(QXSLIB_BUILD_TESTS)
        qxs_test(qxslib_json_config_test tests/unit/json_config_test.cpp QXS::config qxslib.json_config 20)
    endif()
endif()

if(QXSLIB_BUILD_LOG)
    if(NOT TARGET spdlog::spdlog)
        find_package(spdlog 1.15.3 CONFIG REQUIRED)
    endif()
    find_package(Threads REQUIRED)
    add_library(qxs_log STATIC src/log/log.cpp src/log/event_format.cpp)
    add_library(QXS::log ALIAS qxs_log)
    target_link_libraries(qxs_log PUBLIC QXS::core spdlog::spdlog PRIVATE Threads::Threads)
    qxs_library(qxs_log)
    if(QXSLIB_BUILD_TESTS)
        qxs_test(qxslib_log_test tests/unit/log_test.cpp QXS::log qxslib.log 60)
    endif()
endif()

if(QXSLIB_BUILD_NET)
    if(NOT TARGET Boost::url)
        find_package(Boost 1.83 CONFIG REQUIRED COMPONENTS url)
    endif()
    if(NOT TARGET OpenSSL::SSL OR NOT TARGET OpenSSL::Crypto)
        find_package(OpenSSL 3.0 REQUIRED COMPONENTS SSL Crypto)
    endif()
    if(NOT TARGET Threads::Threads)
        find_package(Threads REQUIRED)
    endif()
    add_library(qxs_net STATIC
        src/net/error.cpp
        src/net/url.cpp
        src/net/endpoint.cpp
        src/net/control.cpp
        src/net/resolver.cpp
        src/net/tls.cpp
        src/net/unix.cpp
    )
    add_library(QXS::net ALIAS qxs_net)
    # Типы Boost.Asio и OpenSSL присутствуют в публичных заголовках Net.
    target_link_libraries(qxs_net PUBLIC QXS::core Boost::url OpenSSL::SSL OpenSSL::Crypto Threads::Threads)
    qxs_library(qxs_net)
    if(QXSLIB_BUILD_TESTS)
        qxs_test(qxslib_net_test tests/unit/net_test.cpp QXS::net qxslib.net 60)
        qxs_test(qxslib_net_tls_test tests/unit/net_tls_test.cpp QXS::net qxslib.net_tls 60)
    endif()
endif()

if(QXSLIB_BUILD_HTTP)
    if(NOT TARGET CURL::libcurl)
        find_package(CURL 8.10 REQUIRED)
    endif()
    add_library(qxs_http STATIC src/http/client.cpp src/http/error.cpp)
    add_library(QXS::http ALIAS qxs_http)
    # Net — публичный контракт HTTP. CURL — деталь реализации; CMake
    # транзитивно передаёт link-only dependency статического архива.
    target_link_libraries(qxs_http PUBLIC QXS::net PRIVATE CURL::libcurl Threads::Threads)
    qxs_library(qxs_http)

    if(QXSLIB_BUILD_TESTS)
        # Python и openssl CLI нужны только локальному тестовому серверу.
        find_package(Python3 REQUIRED COMPONENTS Interpreter)
        find_program(QXSLIB_OPENSSL_EXECUTABLE NAMES openssl REQUIRED)
        add_executable(qxslib_http_test
            tests/unit/http_test.cpp
            tests/unit/http_dns_fixture.cpp
        )
        # dlsym используется только тестовым DNS fixture. Production
        # target qxs_http не получает эту тестовую зависимость.
        target_link_libraries(qxslib_http_test PRIVATE QXS::http CURL::libcurl ${CMAKE_DL_LIBS})
        set_target_properties(qxslib_http_test PROPERTIES CXX_EXTENSIONS OFF CXX_SCAN_FOR_MODULES OFF)
        qxs_warnings(qxslib_http_test)
        foreach(mode IN ITEMS plain tls h2 dns)
            add_test(NAME qxslib.http_${mode}
                COMMAND ${Python3_EXECUTABLE}
                    ${CMAKE_CURRENT_SOURCE_DIR}/tests/unit/http_fixture.py
                    $<TARGET_FILE:qxslib_http_test> ${mode} ${QXSLIB_OPENSSL_EXECUTABLE})
            set_tests_properties(qxslib.http_${mode} PROPERTIES TIMEOUT 90 SKIP_RETURN_CODE 77)
        endforeach()
    endif()
endif()

if(QXSLIB_BUILD_WEBSOCKET)
    # Beast header-only: отдельный бинарный пакет не нужен. Boost.URL,
    # Boost.Asio, OpenSSL и Threads получаем транзитивно через QXS::net.
    # Не включаем HTTP/libcurl: WebSocket — независимый потребитель Net.
    add_library(qxs_websocket STATIC
        src/websocket/client.cpp
        src/websocket/error.cpp
        src/websocket/plain.cpp
        src/websocket/tls.cpp
        src/websocket/local.cpp
    )
    add_library(QXS::websocket ALIAS qxs_websocket)
    target_link_libraries(qxs_websocket PUBLIC QXS::net)
    qxs_library(qxs_websocket)

    if(QXSLIB_BUILD_TESTS)
        find_package(Python3 REQUIRED COMPONENTS Interpreter)
        find_program(QXSLIB_OPENSSL_EXECUTABLE NAMES openssl REQUIRED)
        # Повторно используем существующий test-only getaddrinfo fixture.
        # Он не добавляется в production library и не требует QXS::http.
        add_executable(qxslib_websocket_test
            tests/unit/websocket_test.cpp
            tests/unit/http_dns_fixture.cpp
        )
        target_link_libraries(qxslib_websocket_test PRIVATE QXS::websocket ${CMAKE_DL_LIBS})
        set_target_properties(qxslib_websocket_test PROPERTIES CXX_EXTENSIONS OFF CXX_SCAN_FOR_MODULES OFF)
        qxs_warnings(qxslib_websocket_test)
        foreach(mode IN ITEMS plain tls dns)
            add_test(NAME qxslib.websocket_${mode}
                COMMAND ${Python3_EXECUTABLE}
                    ${CMAKE_CURRENT_SOURCE_DIR}/tests/unit/websocket_fixture.py
                    $<TARGET_FILE:qxslib_websocket_test> ${mode} ${QXSLIB_OPENSSL_EXECUTABLE})
            set_tests_properties(qxslib.websocket_${mode} PROPERTIES TIMEOUT 100)
        endforeach()
    endif()
endif()

if(QXSLIB_BUILD_SERVER)
    # Сервер использует Boost.Asio/Beast и OpenSSL, предоставляемые Net.
    # Клиентские HTTP и WebSocket targets не нужны. Не меняем флаги
    # родительского проекта и не требуем тестовых зависимостей потребителю.
    add_library(qxs_server STATIC
        src/server/error.cpp
        src/server/validation.cpp
        src/server/server.cpp
        src/server/plain.cpp
        src/server/tls.cpp
        src/server/local.cpp
    )
    add_library(QXS::server ALIAS qxs_server)
    target_link_libraries(qxs_server PUBLIC QXS::net)
    qxs_library(qxs_server)

    if(QXSLIB_BUILD_TESTS)
        find_package(Python3 REQUIRED COMPONENTS Interpreter)
        find_program(QXSLIB_OPENSSL_EXECUTABLE NAMES openssl REQUIRED)
        add_executable(qxslib_server_test tests/unit/server_test.cpp)
        target_link_libraries(qxslib_server_test PRIVATE QXS::server)
        set_target_properties(qxslib_server_test PROPERTIES CXX_EXTENSIONS OFF CXX_SCAN_FOR_MODULES OFF)
        qxs_warnings(qxslib_server_test)
        # Реальный C++ listener, независимый клиент Python stdlib,
        # временные CA/сертификаты, без внешнего Интернета.
        foreach(mode IN ITEMS plain tls mtls unix pressure)
            add_test(NAME qxslib.server_${mode}
                COMMAND ${Python3_EXECUTABLE}
                    ${CMAKE_CURRENT_SOURCE_DIR}/tests/unit/server_fixture.py
                    $<TARGET_FILE:qxslib_server_test> ${mode} ${QXSLIB_OPENSSL_EXECUTABLE})
            set_tests_properties(qxslib.server_${mode} PROPERTIES TIMEOUT 150)
        endforeach()
    endif()
endif()

# Общий слой БД появляется только при выборе хотя бы одного backend.
# Никаких зависимостей DB -> Net, Boost, curl, JSON или Log. SHA-256
# для opt-in миграций использует OpenSSL Crypto, а не новый hash algorithm.
if(QXSLIB_BUILD_POSTGRES OR QXSLIB_BUILD_SQLITE)
    if(NOT TARGET OpenSSL::Crypto)
        find_package(OpenSSL 3.0 REQUIRED COMPONENTS Crypto)
    endif()
    if(NOT TARGET Threads::Threads)
        find_package(Threads REQUIRED)
    endif()
    add_library(qxs_db STATIC src/db/db.cpp src/db/migration.cpp)
    add_library(QXS::db ALIAS qxs_db)
    target_link_libraries(qxs_db PUBLIC QXS::core PRIVATE OpenSSL::Crypto Threads::Threads)
    qxs_library(qxs_db)
endif()

if(QXSLIB_BUILD_POSTGRES)
    if(NOT TARGET PostgreSQL::PostgreSQL)
        find_package(PostgreSQL 14 REQUIRED)
    endif()
    add_library(qxs_postgres STATIC src/db/postgres.cpp)
    add_library(QXS::postgres ALIAS qxs_postgres)
    # PGconn/PGresult не видны в публичных заголовках. CMake передаёт
    # PRIVATE link-only dependency потребителям статического архива.
    target_link_libraries(qxs_postgres PUBLIC QXS::db PRIVATE PostgreSQL::PostgreSQL)
    qxs_library(qxs_postgres)
    if(QXSLIB_BUILD_TESTS)
        find_package(Python3 REQUIRED COMPONENTS Interpreter)
        find_program(QXSLIB_OPENSSL_EXECUTABLE NAMES openssl REQUIRED)
        add_executable(qxslib_postgres_test tests/unit/postgres_test.cpp)
        target_link_libraries(qxslib_postgres_test PRIVATE QXS::postgres Threads::Threads)
        set_target_properties(qxslib_postgres_test PROPERTIES CXX_EXTENSIONS OFF CXX_SCAN_FOR_MODULES OFF)
        qxs_warnings(qxslib_postgres_test)
        foreach(mode IN ITEMS wire real)
            add_test(NAME qxslib.postgres_${mode}
                COMMAND ${Python3_EXECUTABLE}
                    ${CMAKE_CURRENT_SOURCE_DIR}/tests/unit/postgres_fixture.py
                    $<TARGET_FILE:qxslib_postgres_test> ${mode} ${QXSLIB_OPENSSL_EXECUTABLE})
            set_tests_properties(qxslib.postgres_${mode} PROPERTIES TIMEOUT 240)
        endforeach()
        # Только реальный кластер может быть skipped (нет server binaries,
        # либо запуск под root). Wire fixture не требует установленной БД.
        set_tests_properties(qxslib.postgres_real PROPERTIES SKIP_RETURN_CODE 77)
    endif()
endif()

if(QXSLIB_BUILD_SQLITE)
    if(NOT TARGET SQLite::SQLite3)
        find_package(SQLite3 3.37 REQUIRED)
    endif()
    add_library(qxs_sqlite STATIC src/db/sqlite.cpp)
    add_library(QXS::sqlite ALIAS qxs_sqlite)
    target_link_libraries(qxs_sqlite PUBLIC QXS::db PRIVATE SQLite::SQLite3)
    qxs_library(qxs_sqlite)
    if(QXSLIB_BUILD_TESTS)
        qxs_test(qxslib_sqlite_test tests/unit/sqlite_test.cpp QXS::sqlite qxslib.sqlite 60)
        target_link_libraries(qxslib_sqlite_test PRIVATE Threads::Threads)
    endif()
endif()

if(QXSLIB_BUILD_JOURNAL)
    add_library(qxs_journal STATIC src/db/journal.cpp)
    add_library(QXS::journal ALIAS qxs_journal)
    target_link_libraries(qxs_journal PUBLIC QXS::sqlite)
    qxs_library(qxs_journal)
    if(QXSLIB_BUILD_TESTS)
        qxs_test(qxslib_journal_test tests/unit/journal_test.cpp QXS::journal qxslib.journal 60)
        target_link_libraries(qxslib_journal_test PRIVATE Threads::Threads)
    endif()
endif()

# Математика и безопасность: пять независимых opt-in targets. Только
# Money зависит от Decimal. Decimal не требует compiled Boost libraries,
# а Crypto не требует Net/TLS, libcurl, JSON, DB или Encoding.
if(QXSLIB_BUILD_DECIMAL)
    if(NOT TARGET Boost::headers)
        find_package(Boost 1.83 CONFIG REQUIRED COMPONENTS headers)
    endif()
    add_library(qxs_decimal STATIC src/decimal/decimal.cpp)
    add_library(QXS::decimal ALIAS qxs_decimal)
    # Boost.Multiprecision не входит в публичные заголовки Decimal.
    target_link_libraries(qxs_decimal PUBLIC QXS::core PRIVATE Boost::headers)
    qxs_library(qxs_decimal)
    if(QXSLIB_BUILD_TESTS)
        qxs_test(qxslib_decimal_test tests/unit/decimal_test.cpp QXS::decimal qxslib.decimal 60)
        find_package(Python3 REQUIRED COMPONENTS Interpreter)
        add_test(NAME qxslib.decimal_oracle COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/tests/unit/decimal_oracle.py $<TARGET_FILE:qxslib_decimal_test>)
        set_tests_properties(qxslib.decimal_oracle PROPERTIES TIMEOUT 120)
    endif()
endif()

if(QXSLIB_BUILD_MONEY)
    add_library(qxs_money STATIC src/money/money.cpp)
    add_library(QXS::money ALIAS qxs_money)
    # Публичные типы Money включают Decimal, поэтому PUBLIC, а не PRIVATE.
    target_link_libraries(qxs_money PUBLIC QXS::decimal)
    qxs_library(qxs_money)
    if(QXSLIB_BUILD_TESTS)
        qxs_test(qxslib_money_test tests/unit/money_test.cpp QXS::money qxslib.money 30)
    endif()
endif()

if(QXSLIB_BUILD_MATH)
    add_library(qxs_math STATIC src/math/math.cpp)
    add_library(QXS::math ALIAS qxs_math)
    target_link_libraries(qxs_math PUBLIC QXS::core)
    qxs_library(qxs_math)
    if(QXSLIB_BUILD_TESTS)
        qxs_test(qxslib_math_test tests/unit/math_test.cpp QXS::math qxslib.math 60)
    endif()
endif()

if(QXSLIB_BUILD_CRYPTO)
    if(NOT TARGET OpenSSL::Crypto)
        find_package(OpenSSL 3.0 REQUIRED COMPONENTS Crypto)
    endif()
    add_library(qxs_crypto STATIC src/crypto/crypto.cpp src/crypto/signature.cpp src/crypto/aead.cpp)
    add_library(QXS::crypto ALIAS qxs_crypto)
    # EVP/PImpl: OpenSSL types скрыты, libcrypto — link-only dependency
    # для потребителей статической библиотеки. Без зависимости от libssl.
    target_link_libraries(qxs_crypto PUBLIC QXS::core PRIVATE OpenSSL::Crypto)
    qxs_library(qxs_crypto)
    if(QXSLIB_BUILD_TESTS)
        if(NOT TARGET Threads::Threads)
            find_package(Threads REQUIRED)
        endif()
        qxs_test(qxslib_crypto_test tests/unit/crypto_test.cpp QXS::crypto qxslib.crypto 60)
        target_link_libraries(qxslib_crypto_test PRIVATE Threads::Threads)
        find_package(Python3 REQUIRED COMPONENTS Interpreter)
        find_program(QXSLIB_OPENSSL_EXECUTABLE NAMES openssl REQUIRED)
        add_test(NAME qxslib.crypto_rsa COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/tests/unit/crypto_fixture.py
            $<TARGET_FILE:qxslib_crypto_test> ${QXSLIB_OPENSSL_EXECUTABLE})
        set_tests_properties(qxslib.crypto_rsa PROPERTIES TIMEOUT 180)
    endif()
endif()

if(QXSLIB_BUILD_ENCODING)
    add_library(qxs_encoding STATIC src/encoding/encoding.cpp)
    add_library(QXS::encoding ALIAS qxs_encoding)
    target_link_libraries(qxs_encoding PUBLIC QXS::core)
    qxs_library(qxs_encoding)
    if(QXSLIB_BUILD_TESTS)
        qxs_test(qxslib_encoding_test tests/unit/encoding_test.cpp QXS::encoding qxslib.encoding 60)
    endif()
endif()

# Эксплуатационные компоненты: не требуют Net, DB, JSON, Log или Boost.
# Linux Process использует glibc >= 2.34 (spawn closefrom). CLI11 —
# только при явном выборе CLI, не зависимость Runtime.
if(QXSLIB_BUILD_CONCURRENCY OR QXSLIB_BUILD_PROCESS OR QXSLIB_BUILD_METRICS OR QXSLIB_BUILD_HEALTH)
    if(NOT TARGET Threads::Threads)
        find_package(Threads REQUIRED)
    endif()
endif()

if(QXSLIB_BUILD_CONCURRENCY)
    add_library(qxs_concurrency STATIC src/concurrency/pool.cpp src/concurrency/scheduler.cpp)
    add_library(QXS::concurrency ALIAS qxs_concurrency)
    target_link_libraries(qxs_concurrency PUBLIC QXS::core Threads::Threads)
    qxs_library(qxs_concurrency)
    if(QXSLIB_BUILD_TESTS)
        qxs_test(qxslib_concurrency_test tests/unit/concurrency_test.cpp QXS::concurrency qxslib.concurrency 60)
    endif()
endif()

if(QXSLIB_BUILD_PROCESS)
    add_library(qxs_process STATIC src/process/process.cpp src/process/signals.cpp)
    add_library(QXS::process ALIAS qxs_process)
    target_link_libraries(qxs_process PUBLIC QXS::core PRIVATE Threads::Threads)
    qxs_library(qxs_process)
    if(QXSLIB_BUILD_TESTS)
        qxs_test(qxslib_process_test tests/unit/process_test.cpp QXS::process qxslib.process 60)
        target_link_libraries(qxslib_process_test PRIVATE Threads::Threads)
    endif()
endif()

if(QXSLIB_BUILD_METRICS)
    add_library(qxs_metrics STATIC src/metrics/metrics.cpp)
    add_library(QXS::metrics ALIAS qxs_metrics)
    target_link_libraries(qxs_metrics PUBLIC QXS::core PRIVATE Threads::Threads)
    qxs_library(qxs_metrics)
    if(QXSLIB_BUILD_TESTS)
        qxs_test(qxslib_metrics_test tests/unit/metrics_test.cpp QXS::metrics qxslib.metrics 30)
        target_link_libraries(qxslib_metrics_test PRIVATE Threads::Threads)
    endif()
endif()

if(QXSLIB_BUILD_HEALTH)
    add_library(qxs_health STATIC src/health/health.cpp)
    add_library(QXS::health ALIAS qxs_health)
    target_link_libraries(qxs_health PUBLIC QXS::core PRIVATE Threads::Threads)
    qxs_library(qxs_health)
    if(QXSLIB_BUILD_TESTS)
        qxs_test(qxslib_health_test tests/unit/health_test.cpp QXS::health qxslib.health 30)
        target_link_libraries(qxslib_health_test PRIVATE Threads::Threads)
    endif()
endif()

if(QXSLIB_BUILD_CLI)
    if(NOT TARGET CLI11::CLI11)
        find_package(CLI11 2.4 CONFIG REQUIRED)
    endif()
    add_library(qxs_cli STATIC src/cli/cli.cpp)
    add_library(QXS::cli ALIAS qxs_cli)
    # CLI::App — часть публичного контракта, потребитель получает headers.
    target_link_libraries(qxs_cli PUBLIC QXS::core CLI11::CLI11)
    qxs_library(qxs_cli)
    if(QXSLIB_BUILD_TESTS)
        qxs_test(qxslib_cli_test tests/unit/cli_test.cpp QXS::cli qxslib.cli 30)
    endif()
endif()

if(QXSLIB_BUILD_RUNTIME)
    add_library(qxs_runtime STATIC src/runtime/runtime.cpp)
    add_library(QXS::runtime ALIAS qxs_runtime)
    target_link_libraries(qxs_runtime PUBLIC QXS::concurrency QXS::metrics QXS::health)
    qxs_library(qxs_runtime)
    if(QXSLIB_BUILD_TESTS)
        qxs_test(qxslib_runtime_test tests/unit/runtime_test.cpp QXS::runtime qxslib.runtime 60)
    endif()
endif()

# Этап 12: сквозное приложение не входит в production libraries и не
# добавляет им обратных зависимостей. При полном наборе модулей тесты
# включаются автоматически; TSan без JSON сохраняет основной E2E сценарий.
set(_qxs_example_deps QXS::server QXS::runtime QXS::postgres QXS::sqlite
    QXS::journal QXS::money QXS::crypto QXS::encoding QXS::process)
set(_qxs_example_base TRUE)
foreach(dep IN LISTS _qxs_example_deps)
    if(NOT TARGET ${dep})
        set(_qxs_example_base FALSE)
    endif()
endforeach()
set(_qxs_example_launcher FALSE)
if(_qxs_example_base AND TARGET QXS::config AND TARGET QXS::log AND TARGET QXS::cli)
    set(_qxs_example_launcher TRUE)
endif()
set(_qxs_e2e FALSE)
if(QXSLIB_BUILD_TESTS AND _qxs_example_base AND TARGET QXS::http AND TARGET QXS::websocket AND TARGET QXS::math)
    set(_qxs_e2e TRUE)
endif()
if(QXSLIB_BUILD_EXAMPLES AND NOT _qxs_example_launcher)
    message(FATAL_ERROR "QXSLIB_BUILD_EXAMPLES requires Server Runtime PostgreSQL SQLite Journal Money Crypto Encoding Process Config Log CLI")
endif()
if(QXSLIB_BUILD_EXAMPLES OR _qxs_e2e)
    # OBJECT library: общий service.cpp компилируется ровно один раз.
    # Не создаём новый публичный статический архив или новый API QXS::.
    add_library(qxslib_example_support OBJECT examples/service/service.cpp)
    target_include_directories(qxslib_example_support PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/examples/service")
    target_link_libraries(qxslib_example_support PUBLIC ${_qxs_example_deps} PRIVATE OpenSSL::Crypto)
    qxs_library(qxslib_example_support)
    if(QXSLIB_BUILD_EXAMPLES OR _qxs_example_launcher)
        add_executable(qxslib_example_service examples/service/main.cpp)
        target_link_libraries(qxslib_example_service PRIVATE qxslib_example_support QXS::config QXS::log QXS::cli OpenSSL::Crypto)
        qxs_library(qxslib_example_service)
    endif()
    if(_qxs_e2e)
        find_package(Python3 REQUIRED COMPONENTS Interpreter)
        add_executable(qxslib_service_driver tests/integration/service/driver.cpp)
        target_link_libraries(qxslib_service_driver PRIVATE qxslib_example_support OpenSSL::Crypto)
        qxs_library(qxslib_service_driver)
        add_executable(qxslib_service_client tests/integration/service/client.cpp)
        target_link_libraries(qxslib_service_client PRIVATE qxslib_example_support QXS::http QXS::websocket QXS::math OpenSSL::Crypto)
        qxs_library(qxslib_service_client)
        foreach(mode IN ITEMS sqlite pg)
            add_test(NAME qxslib.integration_${mode} COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/tests/integration/service/fixture.py
                $<TARGET_FILE:qxslib_service_driver> ${mode} $<TARGET_FILE:qxslib_service_client>)
            set_tests_properties(qxslib.integration_${mode} PROPERTIES TIMEOUT 240)
        endforeach()
        set_tests_properties(qxslib.integration_pg PROPERTIES SKIP_RETURN_CODE 77)
        if(TARGET qxslib_example_service)
            add_test(NAME qxslib.integration_example COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/tests/integration/service/fixture.py
                $<TARGET_FILE:qxslib_example_service> example $<TARGET_FILE:qxslib_service_client>)
            set_tests_properties(qxslib.integration_example PROPERTIES TIMEOUT 240)
        endif()
    endif()
endif()

# Настоящие IPC/mTLS клиенты против QXS::server. Сочетание всех трёх
# сетевых модулей; isolated tests сохраняют исходное количество тестов.
if(QXSLIB_BUILD_TESTS AND QXSLIB_BUILD_HTTP AND QXSLIB_BUILD_WEBSOCKET AND QXSLIB_BUILD_SERVER)
    add_executable(qxslib_transport_v2_test tests/unit/transport_v2_test.cpp)
    target_link_libraries(qxslib_transport_v2_test PRIVATE QXS::http QXS::websocket QXS::server)
    set_target_properties(qxslib_transport_v2_test PROPERTIES CXX_EXTENSIONS OFF CXX_SCAN_FOR_MODULES OFF)
    qxs_warnings(qxslib_transport_v2_test)
    add_test(NAME qxslib.transport_v2 COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_CURRENT_SOURCE_DIR}/tests/unit/transport_v2_fixture.py
        $<TARGET_FILE:qxslib_transport_v2_test> ${QXSLIB_OPENSSL_EXECUTABLE})
    set_tests_properties(qxslib.transport_v2 PROPERTIES TIMEOUT 90)
endif()
