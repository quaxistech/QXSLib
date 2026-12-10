cmake_minimum_required(VERSION 3.28)
project(QXSLibFullApplicationConsumer LANGUAGES CXX)

# Настоящий внешний проект. Явно запрашивает все компоненты и пример,
# но не собирает внутренние unit tests QXSLib. add_subdirectory не должен
# изменять глобальные compile flags или навязывать родителю тестовые targets.
set(QXSLIB_BUILD_TESTS OFF)
foreach(component IN ITEMS JSON LOG NET HTTP WEBSOCKET SERVER POSTGRES SQLITE JOURNAL
        DECIMAL MONEY MATH CRYPTO ENCODING CONCURRENCY PROCESS METRICS HEALTH CLI RUNTIME EXAMPLES)
    set(QXSLIB_BUILD_${component} ON)
endforeach()
add_subdirectory("${CMAKE_CURRENT_LIST_DIR}/../../.." "${CMAKE_CURRENT_BINARY_DIR}/qxslib")
foreach(component IN ITEMS core json config log net http websocket server db postgres sqlite journal
        decimal money math crypto encoding concurrency process metrics health cli runtime)
    if(NOT TARGET QXS::${component})
        message(FATAL_ERROR "Missing component QXS::${component}")
    endif()
endforeach()
if(NOT TARGET qxslib_example_service OR TARGET qxslib_core_test OR TARGET qxslib_service_driver OR TARGET qxslib_service_client)
    message(FATAL_ERROR "Unexpected example/test targets")
endif()
# Независимый Python oracle запускает настоящий внешний service, включая
# CLI/config/secrets/log/runtime, и проверяет restart + reconciliation.
find_package(Python3 REQUIRED COMPONENTS Interpreter)
enable_testing()
add_test(NAME qxslib.external_all_consumer COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_CURRENT_LIST_DIR}/../service/fixture.py
    $<TARGET_FILE:qxslib_example_service> example -)
set_tests_properties(qxslib.external_all_consumer PROPERTIES TIMEOUT 240)
